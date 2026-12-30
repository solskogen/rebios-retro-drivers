/*
 * test_rebios_mtrr.c - Host ASan+UBSan unit test suite for common/rebios_mtrr.h.
 *
 * Models x86 / ReBIOS EPT MTRR evaluation and verifies that every generated plan:
 *   - Fits within var_cnt with valid power-of-two naturally-aligned ranges
 *   - Never sets reserved address/mask bits above phys_bits
 *   - Keeps [0, tolud) as MT_WB, [fb_base, fb_base+cov) as MT_WC,
 *     PCI MMIO holes as MT_UC, and ALL high RAM [4 GiB, high_end_4g * 4 GiB) as MT_WB
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "rebios_mtrr.h"

static uint64_t phys_mask_for_bits(uint32_t phys_bits) {
    return (phys_bits >= 64U) ? ~0ULL : ((1ULL << phys_bits) - 1ULL);
}

static int is_pow2_u64(uint64_t v) {
    return v != 0ULL && (v & (v - 1ULL)) == 0ULL;
}

static void validate_plan(const rebios_mtrr_plan_t *p, unsigned long var_cnt, uint32_t phys_bits) {
    unsigned long phys_mask_hi = (phys_bits > 32U) ? ((1UL << (phys_bits - 32U)) - 1UL) : 0UL;
    unsigned long i;

    assert(p->count <= var_cnt);
    assert(p->def_type == REBIOS_MTRR_TYPE_UC || p->def_type == REBIOS_MTRR_TYPE_WB);

    for (i = 0UL; i < p->count; i++) {
        uint64_t base = ((uint64_t)p->base_hi[i] << 32) | (uint64_t)(p->base[i] & 0xFFFFFFFFUL);
        uint64_t size = ((uint64_t)p->size_hi[i] << 32) | (uint64_t)(p->size[i] & 0xFFFFFFFFUL);
        unsigned long mask_lo = rebios_mtrr_entry_mask_lo(p, i);
        unsigned long mask_hi = rebios_mtrr_entry_mask_hi(p, i, phys_mask_hi);
        uint64_t full_mask = ((uint64_t)mask_hi << 32) | (uint64_t)(mask_lo & 0xFFFFF000UL);
        uint64_t phys_mask = phys_mask_for_bits(phys_bits);

        assert(p->type[i] == REBIOS_MTRR_TYPE_UC ||
               p->type[i] == REBIOS_MTRR_TYPE_WC ||
               p->type[i] == REBIOS_MTRR_TYPE_WB);
        assert((mask_lo & REBIOS_MTRR_MASK_VALID) != 0UL);
        assert(size >= 0x1000ULL);
        assert(is_pow2_u64(size));
        assert((base & (size - 1ULL)) == 0ULL);
        /* No reserved bits above phys_bits */
        assert((p->base_hi[i] & ~phys_mask_hi) == 0UL);
        assert((mask_hi & ~phys_mask_hi) == 0UL);
        assert((base & ~phys_mask) == 0ULL);
        assert((full_mask & ~phys_mask) == 0ULL);
        /* MSR mask must match size exactly */
        assert(full_mask == (phys_mask & ~(size - 1ULL)));
    }
}

/* Exact model of ReBIOS mtrr_type() precedence (UC > WC > WB > def_type). */
static unsigned long eval_mtrr_type(
    uint64_t addr,
    const rebios_mtrr_plan_t *p,
    uint32_t phys_bits)
{
    unsigned long phys_mask_hi = (phys_bits > 32U) ? ((1UL << (phys_bits - 32U)) - 1UL) : 0UL;
    unsigned long i;
    int matched = 0;
    int saw_uc = 0;
    int saw_wc = 0;
    int saw_wb = 0;

    for (i = 0UL; i < p->count; i++) {
        uint64_t base = ((uint64_t)p->base_hi[i] << 32) | (uint64_t)(p->base[i] & 0xFFFFFFFFUL);
        unsigned long mask_lo = rebios_mtrr_entry_mask_lo(p, i);
        unsigned long mask_hi = rebios_mtrr_entry_mask_hi(p, i, phys_mask_hi);
        uint64_t mask = ((uint64_t)mask_hi << 32) | (uint64_t)(mask_lo & 0xFFFFF000UL);

        if ((addr & mask) == (base & mask)) {
            matched = 1;
            if (p->type[i] == REBIOS_MTRR_TYPE_UC) saw_uc = 1;
            else if (p->type[i] == REBIOS_MTRR_TYPE_WC) saw_wc = 1;
            else if (p->type[i] == REBIOS_MTRR_TYPE_WB) saw_wb = 1;
        }
    }
    if (!matched) return p->def_type;
    if (saw_uc) return REBIOS_MTRR_TYPE_UC;
    if (saw_wc) return REBIOS_MTRR_TYPE_WC;
    if (saw_wb) return REBIOS_MTRR_TYPE_WB;
    return p->def_type;
}

static void check_region_type(
    const rebios_mtrr_plan_t *p,
    uint32_t phys_bits,
    uint64_t start,
    uint64_t end,
    unsigned long expected)
{
    uint64_t step = 0x100000ULL; /* 1 MiB */
    uint64_t a;
    if (end <= start) return;
    if (end - start > 0x100000000ULL) {
        step = 0x10000000ULL; /* 256 MiB for huge >4G sweeps */
    }
    for (a = start; a < end; a += step) {
        assert(eval_mtrr_type(a, p, phys_bits) == expected);
    }
    assert(eval_mtrr_type(end - 0x1000ULL, p, phys_bits) == expected);
}

static void check_full_layout(
    const rebios_mtrr_plan_t *p,
    unsigned long var_cnt,
    uint32_t phys_bits,
    unsigned long tolud,
    unsigned long fb_base,
    unsigned long cov,
    unsigned long high_end_4g)
{
    uint64_t fb_end = (uint64_t)fb_base + (uint64_t)cov;
    unsigned long g;

    validate_plan(p, var_cnt, phys_bits);
    check_region_type(p, phys_bits, 0ULL, (uint64_t)tolud, REBIOS_MTRR_TYPE_WB);
    check_region_type(p, phys_bits, (uint64_t)tolud, (uint64_t)fb_base, REBIOS_MTRR_TYPE_UC);
    check_region_type(p, phys_bits, (uint64_t)fb_base, fb_end, REBIOS_MTRR_TYPE_WC);
    if (fb_end < 0x100000000ULL) {
        check_region_type(p, phys_bits, fb_end, 0x100000000ULL, REBIOS_MTRR_TYPE_UC);
    }
    for (g = 1UL; g < high_end_4g; g++) {
        uint64_t gs = (uint64_t)g << 32;
        uint64_t ge = gs + 0x100000000ULL;
        check_region_type(p, phys_bits, gs, ge, REBIOS_MTRR_TYPE_WB);
    }
}

static void test_lattepanda_iota_configs(void) {
    static const unsigned long fb_sizes[] = { 0x01000000UL, 0x02000000UL, 0x04000000UL, 0x08000000UL };
    static const unsigned long high_ends[] = { 0UL, 1UL, 3UL, 5UL, 9UL, 17UL };
    static const unsigned long var_cnts[] = { 8UL, 10UL };
    static const uint32_t phys_bits_arr[] = { 36U, 39U };
    size_t i, j, k, m;

    for (m = 0; m < sizeof(phys_bits_arr) / sizeof(phys_bits_arr[0]); m++) {
        uint32_t pb = phys_bits_arr[m];
        unsigned long mask_hi = (pb > 32U) ? ((1UL << (pb - 32U)) - 1UL) : 0UL;
        for (k = 0; k < sizeof(var_cnts) / sizeof(var_cnts[0]); k++) {
            for (i = 0; i < sizeof(fb_sizes) / sizeof(fb_sizes[0]); i++) {
                for (j = 0; j < sizeof(high_ends) / sizeof(high_ends[0]); j++) {
                    rebios_mtrr_plan_t plan;
                    unsigned long cov = 0UL;
                    int ok;
                    /* 64 GiB (high_end_4g=17) needs 39-bit phys_bits (max 512 GiB) */
                    if (pb == 36U && high_ends[j] > 16UL) continue;
                    memset(&plan, 0, sizeof(plan));
                    ok = rebios_mtrr_solve_with_fallback_ex(
                        0xE0000000UL, 0xF8000000UL, fb_sizes[i], 0x00800000UL,
                        var_cnts[k], high_ends[j], mask_hi, &plan, &cov);
                    assert(ok == 1);
                    assert(cov == fb_sizes[i]);
                    /* LattePanda Iota 16 MiB FB at 0xF8000000 MUST select Plan 3 (DEF_TYPE=WB) */
                    if (fb_sizes[i] == 0x01000000UL) {
                        assert(plan.def_type == REBIOS_MTRR_TYPE_WB);
                    }
                    check_full_layout(&plan, var_cnts[k], pb, 0xE0000000UL, 0xF8000000UL, cov, high_ends[j]);
                }
            }
        }
    }
    printf("  [PASS] LattePanda Iota configs (32-bit, 8/16/32/64 GiB, 36/39-bit phys)\n");
}

static void test_plan1_plan2_high_wb_fallback(void) {
    /* Force DEF_TYPE=UC (Plan 1 / Plan 2) by choosing var_cnt tight enough
     * that Plan 3 hole-splitting cannot fit, and verify high RAM stays MT_WB. */
    static const struct {
        unsigned long tolud;
        unsigned long fb_base;
        unsigned long fb_size;
        unsigned long var_cnt;
        unsigned long high_end_4g;
        uint32_t phys_bits;
    } cases[] = {
        { 0xE0000000UL, 0xF5000000UL, 0x00800000UL, 6UL, 3UL, 36U }, /* 8 GiB, Plan 3 needs 7, Plan 1 fits in 6 (3+1+2) */
        { 0xE0000000UL, 0xF5400000UL, 0x00400000UL, 7UL, 5UL, 36U }, /* 16 GiB, Plan 3 needs 8, Plan 1 fits in 7 (3+1+3) */
        { 0xB8000000UL, 0xF8000000UL, 0x01000000UL, 6UL, 3UL, 36U }, /* 8 GiB, Plan 3 needs 8, Plan 1 needs 7, Plan 2 fits in 6 (2+1+1+2) */
        { 0xB8000000UL, 0xF8000000UL, 0x01000000UL, 7UL, 5UL, 36U }, /* 16 GiB, Plan 3 needs 8, Plan 1 needs 8, Plan 2 fits in 7 (2+1+1+3) */
        { 0xDC000000UL, 0xF8000000UL, 0x01000000UL, 8UL, 5UL, 36U }, /* 16 GiB, awkward TOLUD */
        { 0xE0000000UL, 0xF8000000UL, 0x02000000UL, 5UL, 9UL, 39U }, /* 32 GiB, Plan 3 fits in 5 */
        { 0xC0000000UL, 0xF5400000UL, 0x00400000UL, 7UL, 9UL, 39U }, /* 32 GiB, Plan 3 needs 9, Plan 1 fits in 7 (2+1+4) */
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rebios_mtrr_plan_t plan;
        unsigned long mask_hi = (1UL << (cases[i].phys_bits - 32U)) - 1UL;
        int ok;
        memset(&plan, 0, sizeof(plan));
        ok = rebios_mtrr_solve_ex(
            cases[i].tolud, cases[i].fb_base, cases[i].fb_size,
            cases[i].var_cnt, cases[i].high_end_4g, mask_hi, &plan);
        assert(ok == 1);
        check_full_layout(&plan, cases[i].var_cnt, cases[i].phys_bits,
                          cases[i].tolud, cases[i].fb_base, cases[i].fb_size,
                          cases[i].high_end_4g);
    }

    /* Confirm 8 GiB, 16 GiB, and 32 GiB specifically exercised DEF_TYPE=UC + high WB */
    {
        rebios_mtrr_plan_t plan;
        unsigned long mask_hi36 = (1UL << (36U - 32U)) - 1UL;
        unsigned long mask_hi39 = (1UL << (39U - 32U)) - 1UL;

        /* Plan 1 + 8 GiB */
        memset(&plan, 0, sizeof(plan));
        assert(rebios_mtrr_solve_ex(0xE0000000UL, 0xF5000000UL, 0x00800000UL, 6UL, 3UL, mask_hi36, &plan) == 1);
        assert(plan.def_type == REBIOS_MTRR_TYPE_UC);
        assert(plan.count <= 6UL);
        check_full_layout(&plan, 6UL, 36U, 0xE0000000UL, 0xF5000000UL, 0x00800000UL, 3UL);

        /* Plan 2 + 16 GiB */
        memset(&plan, 0, sizeof(plan));
        assert(rebios_mtrr_solve_ex(0xB8000000UL, 0xF8000000UL, 0x01000000UL, 7UL, 5UL, mask_hi36, &plan) == 1);
        assert(plan.def_type == REBIOS_MTRR_TYPE_UC);
        assert(plan.count <= 7UL);
        check_full_layout(&plan, 7UL, 36U, 0xB8000000UL, 0xF8000000UL, 0x01000000UL, 5UL);

        /* Plan 1 + 32 GiB */
        memset(&plan, 0, sizeof(plan));
        assert(rebios_mtrr_solve_ex(0xC0000000UL, 0xF5400000UL, 0x00400000UL, 7UL, 9UL, mask_hi39, &plan) == 1);
        assert(plan.def_type == REBIOS_MTRR_TYPE_UC);
        assert(plan.count <= 7UL);
        check_full_layout(&plan, 7UL, 39U, 0xC0000000UL, 0xF5400000UL, 0x00400000UL, 9UL);
    }
    printf("  [PASS] Plan 1/2 DEF_TYPE=UC fallback preserves >4 GiB WB RAM\n");
}

static void test_coverage_fallback_and_edge_cases(void) {
    rebios_mtrr_plan_t plan;
    unsigned long cov = 0UL;

    /* 16 MiB at 0xF8000000 with tight var_cnt=4 -> falls back or fails cleanly */
    memset(&plan, 0, sizeof(plan));
    if (rebios_mtrr_solve_with_fallback_ex(0xE0000000UL, 0xF8000000UL, 0x01300000UL, 0x00800000UL,
                                           6UL, 5UL, 0xFUL, &plan, &cov)) {
        assert(cov >= 0x00800000UL && cov <= 0x01300000UL);
        check_full_layout(&plan, 6UL, 36U, 0xE0000000UL, 0xF8000000UL, cov, 5UL);
    }

    /* Non-power-of-two full size (20 MiB) fails (Plan 3 needs 8, Plan 1 needs 7),
     * 2 MiB-aligned fb_min_size fallback succeeds with 8 MiB in 6 MTRRs (DEF_TYPE=UC). */
    memset(&plan, 0, sizeof(plan));
    assert(rebios_mtrr_solve_with_fallback_ex(0xE0000000UL, 0xF8000000UL, 0x01400000UL, 0x00800000UL,
                                              6UL, 3UL, 0xFUL, &plan, &cov) == 1);
    assert(cov == 0x00800000UL);
    check_full_layout(&plan, 6UL, 36U, 0xE0000000UL, 0xF8000000UL, cov, 3UL);

    /* Top-of-4GiB wrap: fb_base=0xFF000000, cov=0x01000000 (fb_end == 0) */
    memset(&plan, 0, sizeof(plan));
    assert(rebios_mtrr_solve_ex(0xE0000000UL, 0xFF000000UL, 0x01000000UL, 8UL, 5UL, 0xFUL, &plan) == 1);
    assert(plan.def_type == REBIOS_MTRR_TYPE_WB);
    check_full_layout(&plan, 8UL, 36U, 0xE0000000UL, 0xFF000000UL, 0x01000000UL, 5UL);

    /* Mask helper round-trip */
    assert(rebios_mtrr_mask_to_size(rebios_mtrr_size_to_mask_lo(0x01000000UL)) == 0x01000000UL);
    assert(rebios_mtrr_mask_to_size(rebios_mtrr_size_to_mask_lo(0x00200000UL)) == 0x00200000UL);
    assert(rebios_mtrr_mask_to_size(rebios_mtrr_size_to_mask_lo(0x80000000UL)) == 0x80000000UL);

    /* Invalid inputs rejected cleanly */
    assert(rebios_mtrr_solve_ex(0xE0000000UL, 0xD0000000UL, 0x01000000UL, 8UL, 5UL, 0xFUL, &plan) == 0);
    assert(rebios_mtrr_solve_ex(0xE0000000UL, 0xF8000000UL, 0x00000800UL, 8UL, 5UL, 0xFUL, &plan) == 0);
    assert(rebios_mtrr_solve_ex(0xE0000000UL, 0xFF000000UL, 0x02000000UL, 8UL, 5UL, 0xFUL, &plan) == 0);

    printf("  [PASS] coverage fallback, top-of-4GiB wrap, mask round-trip, invalid inputs\n");
}

static void test_legacy_32bit_wrappers(void) {
    rebios_mtrr_plan_t plan;
    unsigned long cov = 0UL;

    memset(&plan, 0, sizeof(plan));
    assert(rebios_mtrr_solve(0xE0000000UL, 0xF8000000UL, 0x01000000UL, 8UL, &plan) == 1);
    check_full_layout(&plan, 8UL, 36U, 0xE0000000UL, 0xF8000000UL, 0x01000000UL, 0UL);

    memset(&plan, 0, sizeof(plan));
    assert(rebios_mtrr_solve_with_fallback(0xE0000000UL, 0xF8000000UL, 0x01400000UL, 0x00800000UL,
                                           4UL, &plan, &cov) == 1);
    assert(cov == 0x00800000UL);
    check_full_layout(&plan, 4UL, 36U, 0xE0000000UL, 0xF8000000UL, cov, 0UL);

    printf("  [PASS] legacy 32-bit wrappers\n");
}

typedef struct {
    uint32_t phys_bits;
    unsigned long cap_lo;
    unsigned long def_lo;
    unsigned long base_lo[16];
    unsigned long base_hi[16];
    unsigned long mask_lo[16];
    unsigned long mask_hi[16];
    int enter_calls;
    int leave_calls;
    int in_no_cache;
    int wrmsr_outside_no_cache;
} mock_cpu_t;

static mock_cpu_t g_mock_cpu;

static void mock_cpuid(unsigned long leaf, unsigned long *eax, unsigned long *ebx,
                       unsigned long *ecx, unsigned long *edx) {
    *eax = *ebx = *ecx = *edx = 0UL;
    if (leaf == 1UL) {
        *edx = (1UL << 12); /* MTRR supported */
    } else if (leaf == 0x80000000UL) {
        *eax = 0x80000008UL;
    } else if (leaf == 0x80000008UL) {
        *eax = g_mock_cpu.phys_bits;
    }
}

static void mock_rdmsr(unsigned long msr, unsigned long *lo, unsigned long *hi) {
    *lo = *hi = 0UL;
    if (msr == REBIOS_MSR_MTRRCAP) {
        *lo = g_mock_cpu.cap_lo;
    } else if (msr == REBIOS_MSR_MTRR_DEF) {
        *lo = g_mock_cpu.def_lo;
    } else if (msr >= REBIOS_MSR_MTRR_BASE0 && msr < REBIOS_MSR_MTRR_BASE0 + 32UL) {
        unsigned long idx = (msr - REBIOS_MSR_MTRR_BASE0) >> 1;
        if ((msr & 1UL) == 0UL) {
            *lo = g_mock_cpu.base_lo[idx];
            *hi = g_mock_cpu.base_hi[idx];
        } else {
            *lo = g_mock_cpu.mask_lo[idx];
            *hi = g_mock_cpu.mask_hi[idx];
        }
    }
}

static void mock_wrmsr(unsigned long msr, unsigned long lo, unsigned long hi) {
    if (!g_mock_cpu.in_no_cache) {
        g_mock_cpu.wrmsr_outside_no_cache++;
    }
    if (msr == REBIOS_MSR_MTRR_DEF) {
        g_mock_cpu.def_lo = lo;
    } else if (msr >= REBIOS_MSR_MTRR_BASE0 && msr < REBIOS_MSR_MTRR_BASE0 + 32UL) {
        unsigned long idx = (msr - REBIOS_MSR_MTRR_BASE0) >> 1;
        if ((msr & 1UL) == 0UL) {
            g_mock_cpu.base_lo[idx] = lo;
            g_mock_cpu.base_hi[idx] = hi;
        } else {
            g_mock_cpu.mask_lo[idx] = lo;
            g_mock_cpu.mask_hi[idx] = hi;
        }
    }
}

static unsigned long mock_enter_no_cache(unsigned long *saved_cr4_out) {
    g_mock_cpu.enter_calls++;
    g_mock_cpu.in_no_cache = 1;
    *saved_cr4_out = 0xDEADBEEFUL;
    return 0x80010033UL;
}

static void mock_leave_no_cache(unsigned long saved_cr0, unsigned long saved_cr4) {
    assert(saved_cr0 == 0x80010033UL);
    assert(saved_cr4 == 0xDEADBEEFUL);
    assert(g_mock_cpu.in_no_cache == 1);
    g_mock_cpu.in_no_cache = 0;
    g_mock_cpu.leave_calls++;
}

static unsigned long eval_mock_hw_mtrr_type(uint64_t addr) {
    unsigned long var_cnt = g_mock_cpu.cap_lo & 0xFFUL;
    unsigned long i;
    int matched = 0, saw_uc = 0, saw_wc = 0, saw_wt = 0, saw_wp = 0, saw_wb = 0;

    assert((g_mock_cpu.def_lo & REBIOS_MTRR_DEF_E) != 0UL);
    for (i = 0UL; i < var_cnt; i++) {
        if ((g_mock_cpu.mask_lo[i] & REBIOS_MTRR_MASK_VALID) == 0UL) continue;
        {
            uint64_t base = ((uint64_t)g_mock_cpu.base_hi[i] << 32) |
                            (uint64_t)(g_mock_cpu.base_lo[i] & 0xFFFFF000UL);
            uint64_t mask = ((uint64_t)g_mock_cpu.mask_hi[i] << 32) |
                            (uint64_t)(g_mock_cpu.mask_lo[i] & 0xFFFFF000UL);
            unsigned long t = g_mock_cpu.base_lo[i] & 0xFFUL;
            if ((addr & mask) == (base & mask)) {
                matched = 1;
                if (t == REBIOS_MTRR_TYPE_UC) saw_uc = 1;
                else if (t == REBIOS_MTRR_TYPE_WC) saw_wc = 1;
                else if (t == 4UL) saw_wt = 1;
                else if (t == 5UL) saw_wp = 1;
                else if (t == REBIOS_MTRR_TYPE_WB) saw_wb = 1;
            }
        }
    }
    if (!matched) return g_mock_cpu.def_lo & 0xFFUL;
    if (saw_uc) return REBIOS_MTRR_TYPE_UC;
    if (saw_wc) return REBIOS_MTRR_TYPE_WC;
    if (saw_wt) return 4UL;
    if (saw_wp) return 5UL;
    if (saw_wb) return REBIOS_MTRR_TYPE_WB;
    return g_mock_cpu.def_lo & 0xFFUL;
}

static void test_hw_inspect_and_program(void) {
    rebios_mtrr_cpu_ops_t ops;
    rebios_mtrr_hw_state_t st;
    unsigned long rc;

    memset(&ops, 0, sizeof(ops));
    ops.cpuid = mock_cpuid;
    ops.rdmsr = mock_rdmsr;
    ops.wrmsr = mock_wrmsr;
    ops.enter_no_cache = mock_enter_no_cache;
    ops.leave_no_cache = mock_leave_no_cache;

    /* Case 1: ReBIOS default: 10 var MTRRs, 39-bit phys, DEF=WB|FE|E,
     * [0xE0000000, 4G) UC, plus disjoint WP SPI ROM [0xFF000000, 4G) (type 5)
     * and >= 4 GiB UC MMIO at 0x00000004_00000000 (4 GiB). */
    memset(&g_mock_cpu, 0, sizeof(g_mock_cpu));
    g_mock_cpu.phys_bits = 39U;
    g_mock_cpu.cap_lo = 10UL | (1UL << 10); /* VCNT=10, WC=1 */
    g_mock_cpu.def_lo = REBIOS_MTRR_DEF_E | REBIOS_MTRR_DEF_FE | REBIOS_MTRR_TYPE_WB;
    /* MTRR 0: UC [0xE0000000, 0x100000000) (512 MiB) */
    g_mock_cpu.base_lo[0] = 0xE0000000UL | REBIOS_MTRR_TYPE_UC;
    g_mock_cpu.mask_lo[0] = rebios_mtrr_size_to_mask_lo(0x20000000UL);
    g_mock_cpu.mask_hi[0] = 0x7FUL;
    /* MTRR 1: WP (5) SPI ROM [0xFF000000, 0x100000000) (16 MiB) */
    g_mock_cpu.base_lo[1] = 0xFF000000UL | 5UL;
    g_mock_cpu.mask_lo[1] = rebios_mtrr_size_to_mask_lo(0x01000000UL);
    g_mock_cpu.mask_hi[1] = 0x7FUL;
    /* MTRR 2: >= 4 GiB UC MMIO [16 GiB, 20 GiB) */
    g_mock_cpu.base_lo[2] = REBIOS_MTRR_TYPE_UC;
    g_mock_cpu.base_hi[2] = 4UL;
    g_mock_cpu.mask_lo[2] = REBIOS_MTRR_MASK_VALID;
    g_mock_cpu.mask_hi[2] = 0x7FUL;

    rc = rebios_mtrr_inspect_and_solve(&ops, 0xE0000000UL, 0x01000000UL, 0x00800000UL, 3UL, &st);
    assert(rc == REBIOS_MTRR_OK);
    assert(st.already_wc == 0);
    assert(st.tolud == 0xE0000000UL);
    assert(st.pres_cnt == 2UL);
    assert(st.chosen_cov == 0x01000000UL);

    rebios_mtrr_program_cpu(&ops, &st);
    assert(g_mock_cpu.enter_calls == 1 && g_mock_cpu.leave_calls == 1);
    assert(g_mock_cpu.wrmsr_outside_no_cache == 0);

    /* Verify hardware evaluation after programming */
    assert(eval_mock_hw_mtrr_type(0x00100000ULL) == REBIOS_MTRR_TYPE_WB);
    assert(eval_mock_hw_mtrr_type(0xDFFF0000ULL) == REBIOS_MTRR_TYPE_WB);
    assert(eval_mock_hw_mtrr_type(0xE0000000ULL) == REBIOS_MTRR_TYPE_WC);
    assert(eval_mock_hw_mtrr_type(0xE0FF0000ULL) == REBIOS_MTRR_TYPE_WC);
    assert(eval_mock_hw_mtrr_type(0xE1000000ULL) == REBIOS_MTRR_TYPE_UC);
    assert(eval_mock_hw_mtrr_type(0xFE000000ULL) == REBIOS_MTRR_TYPE_UC);
    /* High RAM at 4 GiB stays WB while preserved >=4G UC entry at 16 GiB stays UC */
    assert(eval_mock_hw_mtrr_type(0x100000000ULL) == REBIOS_MTRR_TYPE_WB);
    assert(eval_mock_hw_mtrr_type(0x400000000ULL) == REBIOS_MTRR_TYPE_UC);

    /* Case 2: Re-inspecting already-programmed MTRRs detects already_wc == 1 & no-ops */
    rc = rebios_mtrr_inspect_and_solve(&ops, 0xE0000000UL, 0x01000000UL, 0x00800000UL, 3UL, &st);
    assert(rc == REBIOS_MTRR_OK);
    assert(st.already_wc == 1);
    rebios_mtrr_program_cpu(&ops, &st);
    assert(g_mock_cpu.enter_calls == 1); /* unchanged */

    /* Case 3: Overlapping WP entry with FB is rejected with REBIOS_MTRR_ERR_CONFLICT */
    memset(&g_mock_cpu, 0, sizeof(g_mock_cpu));
    g_mock_cpu.phys_bits = 36U;
    g_mock_cpu.cap_lo = 8UL | (1UL << 10);
    g_mock_cpu.def_lo = REBIOS_MTRR_DEF_E | REBIOS_MTRR_TYPE_WB;
    g_mock_cpu.base_lo[0] = 0xE0000000UL | REBIOS_MTRR_TYPE_UC;
    g_mock_cpu.mask_lo[0] = rebios_mtrr_size_to_mask_lo(0x20000000UL);
    g_mock_cpu.mask_hi[0] = 0xFUL;
    g_mock_cpu.base_lo[1] = 0xF8000000UL | 5UL; /* WP overlapping FB at 0xF8000000 */
    g_mock_cpu.mask_lo[1] = rebios_mtrr_size_to_mask_lo(0x01000000UL);
    g_mock_cpu.mask_hi[1] = 0xFUL;
    rc = rebios_mtrr_inspect_and_solve(&ops, 0xF8000000UL, 0x01000000UL, 0x00800000UL, 0UL, &st);
    assert(rc == REBIOS_MTRR_ERR_CONFLICT);

    printf("  [PASS] rebios_mtrr_inspect_and_solve + rebios_mtrr_program_cpu\n");
}

typedef struct {
    unsigned long pd[1024];
    unsigned long pt0[1024];
    unsigned long invlpg_cnt;
    unsigned long last_invlpg_va;
} mock_pte32_t;

static volatile unsigned long *mock_get_pd_va(void *ctx) {
    mock_pte32_t *m = (mock_pte32_t *)ctx;
    return m->pd;
}

static volatile unsigned long *mock_get_pt_va(void *ctx, unsigned long pde, unsigned long va) {
    mock_pte32_t *m = (mock_pte32_t *)ctx;
    (void)va;
    if ((pde & 0xFFFFF000UL) == 0x00123000UL) {
        return m->pt0;
    }
    return 0;
}

static void mock_invlpg(void *ctx, unsigned long va) {
    mock_pte32_t *m = (mock_pte32_t *)ctx;
    m->invlpg_cnt++;
    m->last_invlpg_va = va;
}

static void test_clear_ptes32(void) {
    mock_pte32_t m;
    rebios_mtrr_pte32_ops_t ops;
    unsigned long before = 0UL, after = 0UL, fixed;
    unsigned long lin_4k = 0x80000000UL;  /* PDE idx 512 */
    unsigned long lin_4m = 0x80400000UL;  /* PDE idx 513 (4 MiB PSE) */

    memset(&m, 0, sizeof(m));
    ops.ctx = &m;
    ops.get_pd_va = mock_get_pd_va;
    ops.get_pt_va = mock_get_pt_va;
    ops.invlpg = mock_invlpg;

    /* Set up 4x 4 KiB PTEs at lin_4k -> phys 0xE0000000 with PCD|PWT (0x18),
     * plus 1 mismatched PTE on page 3 that must NOT be modified. */
    m.pd[512] = 0x00123003UL; /* Present | RW */
    m.pt0[0] = 0xE000001BUL;  /* P | RW | PWT | PCD */
    m.pt0[1] = 0xE0001013UL;  /* P | RW | PCD */
    m.pt0[2] = 0xE000200BUL;  /* P | RW | PWT */
    m.pt0[3] = 0xF000301BUL;  /* Mismatched PA -> must NOT be touched */

    /* PAE enabled (CR4 bit 5 = 0x20) must abort safely with 0 modifications */
    fixed = rebios_mtrr_clear_ptes32(&ops, 0x20UL, lin_4k, 0xE0000000UL, 0x4000UL, &before, &after);
    assert(fixed == 0UL && (m.pt0[0] & 0x18UL) == 0x18UL);

    /* Non-PAE clears PCD|PWT on the 3 matching pages and leaves page 3 intact */
    fixed = rebios_mtrr_clear_ptes32(&ops, 0x00UL, lin_4k, 0xE0000000UL, 0x4000UL, &before, &after);
    assert(fixed == 3UL);
    assert(before == 0xE000001BUL);
    assert(after == 0xE0000003UL);
    assert(m.pt0[0] == 0xE0000003UL);
    assert(m.pt0[1] == 0xE0001003UL);
    assert(m.pt0[2] == 0xE0002003UL);
    assert(m.pt0[3] == 0xF000301BUL);
    assert(m.invlpg_cnt == 3UL);

    /* 4 MiB PSE large PDE at lin_4m -> phys 0xE0400000 */
    m.pd[513] = 0xE040009BUL; /* P | RW | PWT | PCD | PS(0x80) */
    m.invlpg_cnt = 0UL;
    fixed = rebios_mtrr_clear_ptes32(&ops, 0x10UL, lin_4m, 0xE0400000UL, 0x4000UL, &before, &after);
    assert(fixed == 1UL);
    assert(before == 0xE040009BUL);
    assert(after == 0xE0400083UL);
    assert(m.pd[513] == 0xE0400083UL);
    assert(m.invlpg_cnt == 1UL);

    printf("  [PASS] rebios_mtrr_clear_ptes32 (4 KiB PTEs, 4 MiB PSE PDE, PAE & PA-match guards)\n");
}

int main(void) {
    printf("=== rebios_mtrr host unit tests ===\n");
    test_lattepanda_iota_configs();
    test_plan1_plan2_high_wb_fallback();
    test_coverage_fallback_and_edge_cases();
    test_legacy_32bit_wrappers();
    test_hw_inspect_and_program();
    test_clear_ptes32();
    printf("ALL TESTS PASSED\n");
    return 0;
}
