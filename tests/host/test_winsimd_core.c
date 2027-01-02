/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_winsimd_core.c - Host ASan + UBSan Policy, O(1) Hash/LRU, and 4-CPU
 *                       Multi-Thread Migration & Synthetic NMI Race Test Suite
 *
 * Strictly isolated GPL-3.0 host test for drivers/cpu_simd/{core.c,ctxguard.c}.
 */

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ilf.h"
#include "lowlevel.h"
#include "ctxguard.h"

/* ---- Mock Hardware CPU State (per pthreads TLS virtual CPU) ---- */

#define MOCK_CPUS 4u
#define MOCK_AREA_SIZE 832u

typedef struct _MOCK_CPU_HW {
    ILF_U32 cr0;
    ILF_U32 cr4;
    ILF_U64 xcr0;
    ILF_U8  regs[MOCK_AREA_SIZE];
} MOCK_CPU_HW;

static __thread ILF_U32 tls_cpu_id = 0u;
static MOCK_CPU_HW      g_hw[MOCK_CPUS];
static int              g_mock_has_avx2 = 0;
static volatile int     g_nmi_bell[MOCK_CPUS];
static pthread_mutex_t  g_cpu_mtx[MOCK_CPUS];

ILF_U32 ILF_CDECL ilf_has_cpuid(void)
{
    return 1u;
}

void ILF_CDECL ilf_cpuid(ILF_U32 leaf, ILF_U32 sub, ILF_U32 out[4])
{
    out[0] = out[1] = out[2] = out[3] = 0u;
    if (leaf == 0u) {
        out[0] = 0x0Du;
        out[1] = 0x756E6547u; /* "Genu" */
        out[3] = 0x49656E69u; /* "ineI" */
        out[2] = 0x6C65746Eu; /* "ntel" */
    } else if (leaf == 1u) {
        out[0] = 0x000706A8u; /* Gemini Lake / Alder Lake-N style */
        out[1] = (tls_cpu_id * 2u) << 24; /* non-contiguous initial APIC IDs 0, 2, 4, 6 */
        out[3] = (1u << 0) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26); /* FPU..SSE2 */
        out[2] = (1u << 0) | (1u << 9) | (1u << 19) | (1u << 20); /* SSE3..SSE4.2 */
        if (g_mock_has_avx2) {
            out[2] |= (1u << 12) | (1u << 26) | (1u << 28); /* FMA, XSAVE, AVX */
        }
    } else if (leaf == 7u && sub == 0u) {
        if (g_mock_has_avx2) {
            out[1] = (1u << 5); /* AVX2 */
        }
    } else if (leaf == 0x0Du && sub == 0u) {
        out[0] = 0x07u;
        out[1] = (g_hw[tls_cpu_id].xcr0 & ILF_XCR0_AVX) ? 832u : 576u;
        out[2] = 832u;
    } else if (leaf == 0x80000000u) {
        out[0] = 0x80000004u;
    } else if (leaf >= 0x80000002u && leaf <= 0x80000004u) {
        const char *b = g_mock_has_avx2
                        ? "Intel(R) N150                                   "
                        : "Intel(R) Celeron(R) J4125 CPU @ 2.00GHz         ";
        const uint32_t *p = (const uint32_t *)(b + (leaf - 0x80000002u) * 16u);
        memcpy(out, p, 16u);
    }
}

ILF_U32 ILF_CDECL ilf_read_cr0(void) { return g_hw[tls_cpu_id].cr0; }
ILF_U32 ILF_CDECL ilf_read_cr4(void) { return g_hw[tls_cpu_id].cr4; }
void    ILF_CDECL ilf_write_cr4(ILF_U32 v) { g_hw[tls_cpu_id].cr4 = v; }
ILF_U64 ILF_CDECL ilf_xgetbv(ILF_U32 idx) { (void)idx; return g_hw[tls_cpu_id].xcr0; }
void    ILF_CDECL ilf_xsetbv(ILF_U32 idx, ILF_U64 val) { (void)idx; g_hw[tls_cpu_id].xcr0 = val; }

void ILF_CDECL ilf_fxsave(void *area) { memcpy(area, g_hw[tls_cpu_id].regs, 512u); }
void ILF_CDECL ilf_fxrstor(void *area) { memcpy(g_hw[tls_cpu_id].regs, area, 512u); }
void ILF_CDECL ilf_xsave(void *area, ILF_U64 mask)
{
    ILF_U8 *d = (ILF_U8 *)area;
    if (mask & ILF_XCR0_SSE) {
        memcpy(d + 160u, g_hw[tls_cpu_id].regs + 160u, 128u);
        memcpy(d + 24u, g_hw[tls_cpu_id].regs + 24u, 4u);
    }
    if (mask & ILF_XCR0_AVX) {
        memcpy(d + 576u, g_hw[tls_cpu_id].regs + 576u, 128u);
    }
}
void ILF_CDECL ilf_xrstor(void *area, ILF_U64 mask)
{
    const ILF_U8 *s = (const ILF_U8 *)area;
    if (mask & ILF_XCR0_SSE) {
        memcpy(g_hw[tls_cpu_id].regs + 160u, s + 160u, 128u);
        memcpy(g_hw[tls_cpu_id].regs + 24u, s + 24u, 4u);
    }
    if (mask & ILF_XCR0_AVX) {
        memcpy(g_hw[tls_cpu_id].regs + 576u, s + 576u, 128u);
    }
}

ILF_UPTR ILF_CDECL ilf_save_irq(void) { return 0x202u; }
void     ILF_CDECL ilf_restore_irq(ILF_UPTR flags) { (void)flags; }
void     ILF_CDECL ilf_emms(void) {}

ILF_U32 ILF_CDECL cg_clts(void)
{
    ILF_U32 old = g_hw[tls_cpu_id].cr0;
    g_hw[tls_cpu_id].cr0 &= ~0xCu;
    return old;
}
void ILF_CDECL cg_set_cr0(ILF_U32 v) { g_hw[tls_cpu_id].cr0 = v; }

void ILF_CDECL cg_save(void *area)
{
    if (cg_use_xsave) {
        ilf_xsave(area, ((ILF_U64)cg_mask_hi << 32) | cg_mask_lo);
    } else {
        memcpy(area, g_hw[tls_cpu_id].regs + 160u, 128u);
        memcpy((ILF_U8 *)area + 128u, g_hw[tls_cpu_id].regs + 24u, 4u);
    }
}

void ILF_CDECL cg_restore(void *area)
{
    if (cg_use_xsave) {
        ilf_xrstor(area, ((ILF_U64)cg_mask_hi << 32) | cg_mask_lo);
    } else {
        memcpy(g_hw[tls_cpu_id].regs + 160u, area, 128u);
        memcpy(g_hw[tls_cpu_id].regs + 24u, (const ILF_U8 *)area + 128u, 4u);
    }
}

ILF_U32 ILF_CDECL cg_cpu_index(void) { return tls_cpu_id; }
ILF_U32 ILF_CDECL cg_apic_id_now(void) { return tls_cpu_id * 2u; }
ILF_U32 ILF_CDECL cg_rdmsr(ILF_U32 msr, ILF_U32 *hi) { (void)msr; if (hi) *hi = 0u; return 0u; }
void    ILF_CDECL cg_wrmsr(ILF_U32 msr, ILF_U32 lo, ILF_U32 hi) { (void)msr; (void)lo; (void)hi; }

ILF_U32 ILF_CDECL ilf_test_sse1(void) { return 0x0000000Fu; }
ILF_U32 ILF_CDECL ilf_test_sse2(void) { return 0xFFFFFFFFu; }
ILF_U32 ILF_CDECL ilf_test_avx(void)  { return 0x000000FFu; }

void host_mock_send_nmi(ILF_U32 target_cpu)
{
    if (target_cpu < MOCK_CPUS) {
        __atomic_store_n(&g_nmi_bell[target_cpu], 1, __ATOMIC_SEQ_CST);
        /* If target CPU is currently idle (not locked by a running thread),
           service its NMI synchronously on behalf of the idle CPU. */
        if (pthread_mutex_trylock(&g_cpu_mtx[target_cpu]) == 0) {
            ILF_U32 saved_cpu = tls_cpu_id;
            tls_cpu_id = target_cpu;
            (void)cg_on_nmi();
            tls_cpu_id = saved_cpu;
            pthread_mutex_unlock(&g_cpu_mtx[target_cpu]);
        }
    }
}

/* ---- 1. Per-OS & Per-Board Policy Matrix Tests ---- */

static void test_policy_matrix(void)
{
    ILF_CPU_INFO ci;
    ILF_U32 per_slot = 0u;

    /* Case A: Radxa X2L (J4125, SSE4.2, no AVX) on Windows NT 4.0 (OSFXSR=0) */
    memset(g_hw, 0, sizeof(g_hw));
    g_hw[0].cr0 = ILF_CR0_MP | ILF_CR0_TS | ILF_CR0_NE; /* CR0.TS=1 at boot! */
    g_mock_has_avx2 = 0;
    tls_cpu_id = 0u;

    cg_reset_state();
    ilf_detect(&ci);
    assert((ci.features & ILF_FEAT_SSE42) != 0u);
    assert((ci.features & ILF_FEAT_AVX) == 0u);
    assert(ilf_apply_policy_ex(&ci, 0, 0) == ILF_STATUS_SUCCESS);
    assert(ci.disp_mmx == ILF_DISP_OS_MANAGED);
    assert(ci.disp_sse == ILF_DISP_DRIVER_ENABLED);
    assert(ci.disp_avx == ILF_DISP_ABSENT);
    /* CRITICAL invariant: OSXMMEXCPT MUST remain 0 on NT 4.0 / Win98 FE! */
    assert((ci.cr4_after & ILF_CR4_OSFXSR) != 0u);
    assert((ci.cr4_after & ILF_CR4_OSXMMEXCPT) == 0u);
    /* CR0.TS must survive ilf_selftest untouched! */
    assert(ilf_selftest(&ci) == ILF_ST_SSE2);
    assert((g_hw[0].cr0 & ILF_CR0_TS) != 0u);
    assert(cg_plan(&ci, &per_slot) == 1u);
    assert(cg_use_xsave == 0u);
    assert(cg_mask_lo == ILF_XCR0_SSE);

    /* Case B: NT 4.0 even when BIOS pre-set CR4.OSFXSR=1 -> os_saves_xmm=0 MUST still guard XMM! */
    memset(g_hw, 0, sizeof(g_hw));
    g_hw[0].cr4 = ILF_CR4_OSFXSR;
    cg_reset_state();
    ilf_detect(&ci);
    assert(ilf_apply_policy_ex(&ci, 0, 0) == ILF_STATUS_SUCCESS);
    assert(ci.disp_sse == ILF_DISP_DRIVER_ENABLED);
    assert(cg_plan(&ci, &per_slot) == 1u);

    /* Case C: Radxa X2L on Win98 SE / Win2k / XP x86 (OSFXSR=1) -> zero #NM guard needed! */
    memset(g_hw, 0, sizeof(g_hw));
    g_hw[0].cr4 = ILF_CR4_OSFXSR | ILF_CR4_OSXMMEXCPT;
    cg_reset_state();
    ilf_detect(&ci);
    assert(ilf_apply_policy_ex(&ci, -1, 0) == ILF_STATUS_SUCCESS);
    assert(ci.disp_sse == ILF_DISP_OS_MANAGED);
    assert(cg_plan(&ci, &per_slot) == 0u);

    /* Case D: LattePanda Iota (N150, AVX2) on Win2k / Win98 SE -> XMM OS_MANAGED, YMM_Hi128 GUARDED! */
    memset(g_hw, 0, sizeof(g_hw));
    g_hw[0].cr4 = ILF_CR4_OSFXSR | ILF_CR4_OSXMMEXCPT;
    g_hw[0].xcr0 = ILF_XCR0_X87 | ILF_XCR0_SSE;
    g_mock_has_avx2 = 1;
    cg_reset_state();
    ilf_detect(&ci);
    assert((ci.features & ILF_FEAT_AVX2) != 0u);
    assert(ilf_apply_policy_ex(&ci, -1, 0) == ILF_STATUS_SUCCESS);
    assert(ci.disp_sse == ILF_DISP_OS_MANAGED);
    assert(ci.disp_avx == ILF_DISP_DRIVER_ENABLED);
    assert((ci.cr4_after & ILF_CR4_OSXSAVE) != 0u);
    assert(ci.xcr0_after == (ILF_XCR0_X87 | ILF_XCR0_SSE | ILF_XCR0_AVX));
    assert(cg_plan(&ci, &per_slot) == 1u);
    assert(cg_use_xsave == 1u);
    assert(cg_mask_lo == ILF_XCR0_AVX); /* ONLY YMM_Hi128! */

    /* Case E: LattePanda Iota on NT 4.0 -> BOTH XMM and YMM_Hi128 GUARDED, OSXMMEXCPT=0! */
    memset(g_hw, 0, sizeof(g_hw));
    g_hw[0].xcr0 = ILF_XCR0_X87;
    cg_reset_state();
    ilf_detect(&ci);
    assert(ilf_apply_policy_ex(&ci, 0, 0) == ILF_STATUS_SUCCESS);
    assert(ci.disp_sse == ILF_DISP_DRIVER_ENABLED);
    assert(ci.disp_avx == ILF_DISP_DRIVER_ENABLED);
    assert((ci.cr4_after & ILF_CR4_OSXMMEXCPT) == 0u);
    assert(cg_plan(&ci, &per_slot) == 1u);
    assert(cg_mask_lo == (ILF_XCR0_SSE | ILF_XCR0_AVX));

    /* Rollback check if guard setup fails */
    ilf_rollback_cpu(&ci);
    assert((g_hw[0].cr4 & (ILF_CR4_OSXSAVE | ILF_CR4_OSFXSR)) == 0u);

    /* Case F: LattePanda Iota on Windows XP x64 -> CRITICAL PatchGuard-safe fix:
       OSXSAVE MUST remain 0 and AVX MUST be BLOCKED! */
    memset(g_hw, 0, sizeof(g_hw));
    g_hw[0].cr4 = ILF_CR4_OSFXSR | ILF_CR4_OSXMMEXCPT;
    g_hw[0].xcr0 = ILF_XCR0_X87 | ILF_XCR0_SSE;
    cg_reset_state();
    ilf_detect(&ci);
    assert(ilf_apply_policy_ex(&ci, 1, 1) == ILF_STATUS_SUCCESS);
    assert(ci.disp_sse == ILF_DISP_OS_MANAGED);
    assert(ci.disp_avx == ILF_DISP_BLOCKED);
    assert((ci.cr4_after & ILF_CR4_OSXSAVE) == 0u);
    assert(cg_plan(&ci, &per_slot) == 0u);

    printf("  [PASS] Policy matrix (NT4, Win98 FE/SE, Win2k/XP, XP x64, rollback)\n");
}

/* ---- 2. O(1) Hash Lookup, Thread-Exit Free-List & LRU Eviction Test ---- */

static void test_hash_and_lru(void)
{
    ILF_CPU_INFO ci;
    ILF_U32 per_slot = 0u, alloc_bytes;
    void *mem;
    ILF_UPTR t;

    memset(g_hw, 0, sizeof(g_hw));
    g_mock_has_avx2 = 0;
    tls_cpu_id = 0u;
    cg_reset_state();
    ilf_detect(&ci);
    (void)ilf_apply_policy_ex(&ci, 0, 0);
    assert(cg_plan(&ci, &per_slot) == 1u);

    alloc_bytes = 68u * per_slot + 256u; /* ~64 slots */
    mem = calloc(1u, alloc_bytes);
    assert(mem != NULL);
    assert(cg_setup(mem, alloc_bytes) == 1);
    cg_set_cpus(1u);
    cg_mark_armed(1u);
    assert(g_cg.slots >= 32u && g_cg.slots <= 70u);

    /* Touch 1000 distinct threads -> exercises O(1) hash collisions + LRU reuse */
    for (t = 0x10000u; t < 0x10000u + 1000u * 0x40u; t += 0x40u) {
        cg_on_nm(t);
    }
    assert(g_cg.lost == 0u);
    assert(g_cg.reused > 900u);

    /* Exit every active thread and verify slot reclamation */
    for (t = 0x10000u; t < 0x10000u + 1000u * 0x40u; t += 0x40u) {
        cg_thread_exit(t);
    }
    assert(cg_active_slots() == 0u);
    assert(g_cg.released == g_cg.slots);

    free(mem);
    printf("  [PASS] O(1) 2048-bucket hash lookup, free-list recycling & LRU eviction\n");
}

/* ---- 3. 4-CPU Multi-Thread Preemption, Cyclic Migration & Synthetic NMI Stress ---- */

#define SIM_THREADS 12

typedef struct _SIM_THREAD_ARG {
    int      tid;
    uint8_t  xmm_expected[128];
    uint8_t  ymm_expected[128];
} SIM_THREAD_ARG;

static void *sim_thread_fn(void *arg)
{
    SIM_THREAD_ARG *st = (SIM_THREAD_ARG *)arg;
    ILF_UPTR handle = (ILF_UPTR)(0x80000000u + (unsigned)st->tid * 0x100u);
    int step;
    int first_touch = 1;

    for (step = 0; step < 300; step++) {
        /* Migrate across all 4 virtual CPUs in opposite/cyclic orders */
        ILF_U32 cpu = (ILF_U32)((st->tid * 3 + step) % (int)MOCK_CPUS);

        pthread_mutex_lock(&g_cpu_mtx[cpu]);
        tls_cpu_id = cpu;

        /* Check if a pending synthetic NMI arrived on this CPU before our slice */
        if (__atomic_exchange_n(&g_nmi_bell[cpu], 0, __ATOMIC_SEQ_CST)) {
            (void)cg_on_nmi();
        }

        /* Simulate lazy #NM fault on first SIMD instruction of this time slice */
        cg_on_nm(handle);

        if (first_touch) {
            /* Fresh thread MUST receive clean zeroed XMM + YMM_Hi128 and MXCSR=0x1F80 */
            uint32_t mxcsr = 0u;
            int z;
            memcpy(&mxcsr, g_hw[cpu].regs + 24u, 4u);
            assert(mxcsr == 0x1F80u);
            for (z = 0; z < 128; z++) {
                assert(g_hw[cpu].regs[160 + z] == 0u);
                assert(g_hw[cpu].regs[576 + z] == 0u);
            }
            memcpy(g_hw[cpu].regs + 160u, st->xmm_expected, 128u);
            memcpy(g_hw[cpu].regs + 576u, st->ymm_expected, 128u);
            first_touch = 0;
        } else {
            /* Returning / migrated thread MUST find its exact XMM + YMM_Hi128 intact! */
            assert(memcmp(g_hw[cpu].regs + 160u, st->xmm_expected, 128u) == 0);
            assert(memcmp(g_hw[cpu].regs + 576u, st->ymm_expected, 128u) == 0);
            /* Mutate pattern deterministically for next migration */
            st->xmm_expected[step & 127] ^= (uint8_t)(0xA5u + st->tid);
            st->ymm_expected[(step * 3) & 127] ^= (uint8_t)(0x5Au + st->tid);
            memcpy(g_hw[cpu].regs + 160u, st->xmm_expected, 128u);
            memcpy(g_hw[cpu].regs + 576u, st->ymm_expected, 128u);
        }

        /* Service any NMI bell that rang while we owned this CPU */
        if (__atomic_exchange_n(&g_nmi_bell[cpu], 0, __ATOMIC_SEQ_CST)) {
            (void)cg_on_nmi();
        }

        pthread_mutex_unlock(&g_cpu_mtx[cpu]);
    }

    pthread_mutex_lock(&g_cpu_mtx[0]);
    tls_cpu_id = 0u;
    cg_thread_exit(handle);
    pthread_mutex_unlock(&g_cpu_mtx[0]);
    return NULL;
}

static void test_smp_multithread_migrations(void)
{
    ILF_CPU_INFO ci;
    ILF_U32 per_slot = 0u, alloc_bytes, c;
    void *mem;
    pthread_t th[SIM_THREADS];
    SIM_THREAD_ARG args[SIM_THREADS];
    int i, j;

    memset(g_hw, 0, sizeof(g_hw));
    memset((void *)g_nmi_bell, 0, sizeof(g_nmi_bell));
    for (c = 0u; c < MOCK_CPUS; c++) {
        pthread_mutex_init(&g_cpu_mtx[c], NULL);
        g_hw[c].xcr0 = ILF_XCR0_X87;
    }

    g_mock_has_avx2 = 1;
    tls_cpu_id = 0u;
    cg_reset_state();
    ilf_detect(&ci);
    for (c = 0u; c < MOCK_CPUS; c++) {
        tls_cpu_id = c;
        (void)ilf_apply_policy_ex(&ci, 0, 0);
        cg_apic_index[c * 2u] = (ILF_U8)c;
        cg_apic_id[c] = c * 2u;
    }
    tls_cpu_id = 0u;
    assert(cg_plan(&ci, &per_slot) == 1u);

    alloc_bytes = 64u * per_slot + 512u;
    mem = calloc(1u, alloc_bytes);
    assert(mem != NULL);
    assert(cg_setup(mem, alloc_bytes) == 1);
    cg_set_cpus(MOCK_CPUS);
    cg_mark_armed(MOCK_CPUS);

    for (i = 0; i < SIM_THREADS; i++) {
        args[i].tid = i;
        for (j = 0; j < 128; j++) {
            args[i].xmm_expected[j] = (uint8_t)(0x11 * (i + 1) + j * 3);
            args[i].ymm_expected[j] = (uint8_t)(0x23 * (i + 1) + j * 7);
        }
        assert(pthread_create(&th[i], NULL, sim_thread_fn, &args[i]) == 0);
    }
    for (i = 0; i < SIM_THREADS; i++) {
        pthread_join(th[i], NULL);
    }

    /* Drain any leftover synthetic NMI bells and verify genuine NMI returns 0 */
    for (c = 0u; c < MOCK_CPUS; c++) {
        tls_cpu_id = c;
        while (cg_on_nmi() != 0u) {
        }
        assert(cg_on_nmi() == 0u);
        pthread_mutex_destroy(&g_cpu_mtx[c]);
    }

    assert(g_cg.lost == 0u);
    assert(g_cg.swaps > 500u);
    assert(g_cg.migrations > 100u);
    assert(cg_active_slots() == 0u);

    printf("  [PASS] 4-CPU SMP pthreads stress (%u #NM swaps, %u migrations, %u NMI flushes, 0 lost)\n",
           g_cg.swaps, g_cg.migrations, g_cg.flushes);
    free(mem);
}

int main(void)
{
    printf("=== Host WINSIMD Core & SMP Context-Guard Test Suite ===\n");
    test_policy_matrix();
    test_hash_and_lru();
    test_smp_multithread_migrations();
    printf("ALL HOST WINSIMD TESTS PASSED\n");
    return 0;
}
