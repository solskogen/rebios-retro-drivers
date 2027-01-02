/*
 * rebios_mtrr.h - Shared ReBIOS Write-Combining (MT_WC) MTRR Solver
 *
 * Pure freestanding C89 header shared by:
 *   - Windows 98 / 98SE MiniVDD: drivers/display_igfx/vxd_vesa.c (OpenWatcom v2)
 *   - Windows 2000 Video Miniport: drivers/display_igfx2k/igfx2k.c (MinGW-w64)
 *
 * Converts ReBIOS's default DEF_TYPE=WB + MT_UC PCI-hole MTRRs into a valid
 * <= var_cnt configuration that assigns MT_WB to [0, tolud), MT_WC to the
 * linear framebuffer, and MT_UC to the rest of the PCI hole so ReBIOS EPT
 * flips the framebuffer leaves to MT_WC (~50x-150x write speedup).
 */

#ifndef _REBIOS_MTRR_H_
#define _REBIOS_MTRR_H_

#if defined(__WATCOMC__)
#define REBIOS_MTRR_INLINE static __inline
#elif defined(__GNUC__) || defined(__clang__)
#define REBIOS_MTRR_INLINE static __inline__
#else
#define REBIOS_MTRR_INLINE static
#endif

#define REBIOS_MSR_MTRRCAP     0x000000FEUL
#define REBIOS_MSR_MTRR_DEF    0x000002FFUL
#define REBIOS_MSR_MTRR_BASE0  0x00000200UL

#define REBIOS_MTRR_TYPE_UC    0UL
#define REBIOS_MTRR_TYPE_WC    1UL
#define REBIOS_MTRR_TYPE_WB    6UL

#define REBIOS_MTRR_DEF_FE     (1UL << 10)
#define REBIOS_MTRR_DEF_E      (1UL << 11)
#define REBIOS_MTRR_MASK_VALID (1UL << 11)

typedef struct _rebios_mtrr_plan_t
{
	unsigned long base[16];
	unsigned long base_hi[16];
	unsigned long size[16];
	unsigned long size_hi[16];
	unsigned long type[16];
	unsigned long count;
	unsigned long def_type;
} rebios_mtrr_plan_t;

static __inline unsigned long rebios_mtrr_mask_to_size(unsigned long mask_lo)
{
	return (0UL - (mask_lo & 0xFFFFF000UL)) & 0xFFFFFFFFUL;
}

static __inline unsigned long rebios_mtrr_size_to_mask_lo(unsigned long size)
{
	return ((~(size - 1UL)) & 0xFFFFF000UL) | REBIOS_MTRR_MASK_VALID;
}

static __inline unsigned long rebios_mtrr_entry_mask_lo(
	const rebios_mtrr_plan_t *p,
	unsigned long idx)
{
	if (p->size_hi[idx] != 0UL)
	{
		return REBIOS_MTRR_MASK_VALID;
	}
	return rebios_mtrr_size_to_mask_lo(p->size[idx]);
}

static __inline unsigned long rebios_mtrr_entry_mask_hi(
	const rebios_mtrr_plan_t *p,
	unsigned long idx,
	unsigned long phys_mask_hi)
{
	if (p->size_hi[idx] != 0UL)
	{
		return (~(p->size_hi[idx] - 1UL)) & phys_mask_hi;
	}
	return phys_mask_hi;
}

REBIOS_MTRR_INLINE int rebios_mtrr_append_range(
	unsigned long start,
	unsigned long end,
	unsigned long type,
	rebios_mtrr_plan_t *p,
	unsigned long max_cnt)
{
	unsigned long cur = start & 0xFFFFFFFFUL;
	end &= 0xFFFFFFFFUL;

	if (cur == end)
	{
		return 1;
	}
	if (end != 0UL && end < cur)
	{
		return 0;
	}
	for (;;)
	{
		unsigned long blk = 0x80000000UL;
		if (!(end == 0UL && cur == 0UL))
		{
			unsigned long rem = (end == 0UL) ? (((~cur) & 0xFFFFFFFFUL) + 1UL) : (end - cur);
			while (blk > rem || (cur & (blk - 1UL)) != 0UL)
			{
				blk >>= 1;
			}
		}
		if (blk < 0x1000UL || p->count >= max_cnt)
		{
			return 0;
		}
		p->base[p->count] = cur;
		p->base_hi[p->count] = 0UL;
		p->size[p->count] = blk;
		p->size_hi[p->count] = 0UL;
		p->type[p->count] = type;
		p->count++;
		cur = (cur + blk) & 0xFFFFFFFFUL;
		if (end == 0UL)
		{
			if (cur == 0UL) break;
		}
		else if (cur >= end)
		{
			break;
		}
	}
	return 1;
}

REBIOS_MTRR_INLINE int rebios_mtrr_append_high_wb(
	unsigned long high_end_4g,
	unsigned long phys_mask_hi,
	rebios_mtrr_plan_t *p,
	unsigned long max_cnt)
{
	unsigned long cur;

	if (high_end_4g <= 1UL)
	{
		return 1;
	}
	if (phys_mask_hi == 0UL)
	{
		return 0;
	}
	cur = 1UL;
	while (cur < high_end_4g)
	{
		unsigned long blk = cur & (((~cur) & 0xFFFFFFFFUL) + 1UL);
		while (blk > 1UL && (cur | (blk - 1UL)) > phys_mask_hi)
		{
			blk >>= 1;
		}
		if (cur > phys_mask_hi || (cur | (blk - 1UL)) > phys_mask_hi || p->count >= max_cnt)
		{
			return 0;
		}
		p->base[p->count] = 0UL;
		p->base_hi[p->count] = cur;
		p->size[p->count] = 0UL;
		p->size_hi[p->count] = blk;
		p->type[p->count] = REBIOS_MTRR_TYPE_WB;
		p->count++;
		if (((cur + blk) & 0xFFFFFFFFUL) <= cur)
		{
			break;
		}
		cur = (cur + blk) & 0xFFFFFFFFUL;
	}
	return 1;
}

REBIOS_MTRR_INLINE int rebios_mtrr_solve_ex(
	unsigned long tolud,
	unsigned long fb_base,
	unsigned long cov,
	unsigned long var_cnt,
	unsigned long high_end_4g,
	unsigned long phys_mask_hi,
	rebios_mtrr_plan_t *best)
{
	unsigned long fb_end;
	unsigned long align;
	int have_best = 0;
	rebios_mtrr_plan_t cand;

	if (cov < 0x1000UL || fb_base < tolud)
	{
		return 0;
	}
	fb_end = (fb_base + cov) & 0xFFFFFFFFUL;
	if (fb_base > (0xFFFFFFFFUL - cov) && fb_end != 0UL)
	{
		return 0;
	}

	/* Priority 1 (Plan 3): Subtractive hole-splitting with DEF_TYPE = WB.
	 * Preserves ReBIOS's WB default for all RAM >= 4 GiB with zero extra MTRRs. */
	cand.count = 0UL;
	cand.def_type = REBIOS_MTRR_TYPE_WB;
	if (rebios_mtrr_append_range(tolud, fb_base, REBIOS_MTRR_TYPE_UC, &cand, var_cnt) &&
	    rebios_mtrr_append_range(fb_base, fb_end, REBIOS_MTRR_TYPE_WC, &cand, var_cnt) &&
	    (fb_end == 0UL || rebios_mtrr_append_range(fb_end, 0UL, REBIOS_MTRR_TYPE_UC, &cand, var_cnt)))
	{
		*best = cand;
		return 1;
	}

	/* Priority 2 (Plan 1): Additive WB [0, tolud) + WC [fb_base, fb_end) + high WB, DEF_TYPE = UC */
	cand.count = 0UL;
	cand.def_type = REBIOS_MTRR_TYPE_UC;
	if (rebios_mtrr_append_range(0UL, tolud, REBIOS_MTRR_TYPE_WB, &cand, var_cnt) &&
	    rebios_mtrr_append_range(fb_base, fb_end, REBIOS_MTRR_TYPE_WC, &cand, var_cnt) &&
	    rebios_mtrr_append_high_wb(high_end_4g, phys_mask_hi, &cand, var_cnt))
	{
		*best = cand;
		have_best = 1;
	}

	/* Priority 2 (Plan 2): Additive WB [0, wb_top) + subtractive UC [tolud, wb_top) + WC [fb_base, fb_end) + high WB, DEF_TYPE = UC */
	for (align = 0x01000000UL; align <= 0x40000000UL; align <<= 1)
	{
		unsigned long wb_top = ((tolud + (align - 1UL)) & ~(align - 1UL)) & 0xFFFFFFFFUL;
		if (wb_top > tolud && wb_top <= fb_base)
		{
			cand.count = 0UL;
			cand.def_type = REBIOS_MTRR_TYPE_UC;
			if (rebios_mtrr_append_range(0UL, wb_top, REBIOS_MTRR_TYPE_WB, &cand, var_cnt) &&
			    rebios_mtrr_append_range(tolud, wb_top, REBIOS_MTRR_TYPE_UC, &cand, var_cnt) &&
			    rebios_mtrr_append_range(fb_base, fb_end, REBIOS_MTRR_TYPE_WC, &cand, var_cnt) &&
			    rebios_mtrr_append_high_wb(high_end_4g, phys_mask_hi, &cand, var_cnt))
			{
				if (!have_best || cand.count < best->count)
				{
					*best = cand;
					have_best = 1;
				}
			}
		}
	}

	return have_best;
}

REBIOS_MTRR_INLINE int rebios_mtrr_solve(
	unsigned long tolud,
	unsigned long fb_base,
	unsigned long cov,
	unsigned long var_cnt,
	rebios_mtrr_plan_t *best)
{
	return rebios_mtrr_solve_ex(tolud, fb_base, cov, var_cnt, 0UL, 0UL, best);
}

REBIOS_MTRR_INLINE int rebios_mtrr_solve_with_fallback_ex(
	unsigned long tolud,
	unsigned long fb_base,
	unsigned long fb_size,
	unsigned long fb_min_size,
	unsigned long var_cnt,
	unsigned long high_end_4g,
	unsigned long phys_mask_hi,
	rebios_mtrr_plan_t *best,
	unsigned long *chosen_cov_out)
{
	unsigned long full_cov = fb_size & ~0xFFFUL;

	if (rebios_mtrr_solve_ex(tolud, fb_base, full_cov, var_cnt, high_end_4g, phys_mask_hi, best))
	{
		if (chosen_cov_out) *chosen_cov_out = full_cov;
		return 1;
	}
	if (fb_min_size > 0UL && fb_min_size <= 0xFFE00000UL)
	{
		unsigned long cov2 = (fb_min_size + 0x1FFFFFUL) & ~0x1FFFFFUL;
		if (cov2 > full_cov) cov2 = full_cov;
		if (rebios_mtrr_solve_ex(tolud, fb_base, cov2, var_cnt, high_end_4g, phys_mask_hi, best))
		{
			if (chosen_cov_out) *chosen_cov_out = cov2;
			return 1;
		}
	}
	if (fb_min_size > 0UL && fb_min_size <= 0xFFF00000UL)
	{
		unsigned long cov3 = (fb_min_size + 0xFFFFFUL) & ~0xFFFFFUL;
		if (cov3 > full_cov) cov3 = full_cov;
		if (rebios_mtrr_solve_ex(tolud, fb_base, cov3, var_cnt, high_end_4g, phys_mask_hi, best))
		{
			if (chosen_cov_out) *chosen_cov_out = cov3;
			return 1;
		}
	}
	return 0;
}

REBIOS_MTRR_INLINE int rebios_mtrr_solve_with_fallback(
	unsigned long tolud,
	unsigned long fb_base,
	unsigned long fb_size,
	unsigned long fb_min_size,
	unsigned long var_cnt,
	rebios_mtrr_plan_t *best,
	unsigned long *chosen_cov_out)
{
	return rebios_mtrr_solve_with_fallback_ex(
		tolud, fb_base, fb_size, fb_min_size, var_cnt, 0UL, 0UL, best, chosen_cov_out);
}

/* ---- Shared Hardware MTRR Inspection, Programming & 32-bit PTE WC Fix --- */

#define REBIOS_MTRR_OK              0UL
#define REBIOS_MTRR_ERR_PARAM       0xE0000001UL
#define REBIOS_MTRR_ERR_NO_MTRR     0xE0000002UL
#define REBIOS_MTRR_ERR_CAP         0xE0000003UL
#define REBIOS_MTRR_ERR_DEF_TYPE    0xE0000004UL
#define REBIOS_MTRR_ERR_CONFLICT    0xE0000005UL
#define REBIOS_MTRR_ERR_BAD_MASK    0xE0000006UL
#define REBIOS_MTRR_ERR_NOT_IN_UC   0xE0000007UL
#define REBIOS_MTRR_ERR_NO_SOL      0xE0000008UL

typedef struct _rebios_mtrr_cpu_ops_t
{
	void (*cpuid)(unsigned long leaf,
	              unsigned long *eax,
	              unsigned long *ebx,
	              unsigned long *ecx,
	              unsigned long *edx);
	void (*rdmsr)(unsigned long msr, unsigned long *lo, unsigned long *hi);
	void (*wrmsr)(unsigned long msr, unsigned long lo, unsigned long hi);
	unsigned long (*enter_no_cache)(unsigned long *saved_cr4_out);
	void (*leave_no_cache)(unsigned long saved_cr0, unsigned long saved_cr4);
} rebios_mtrr_cpu_ops_t;

typedef struct _rebios_mtrr_hw_state_t
{
	rebios_mtrr_plan_t plan;
	unsigned long var_cnt;
	unsigned long def_lo;
	unsigned long mask_hi;
	unsigned long tolud;
	unsigned long chosen_cov;
	unsigned long pres_blo[16];
	unsigned long pres_bhi[16];
	unsigned long pres_mlo[16];
	unsigned long pres_mhi[16];
	unsigned long pres_cnt;
	int already_wc;
} rebios_mtrr_hw_state_t;

REBIOS_MTRR_INLINE int rebios_mtrr_ranges_overlap32(
	unsigned long a_base,
	unsigned long a_size,
	unsigned long b_base,
	unsigned long b_size)
{
	unsigned long a_last;
	unsigned long b_last;

	if (a_size == 0UL || b_size == 0UL)
	{
		return 0;
	}
	a_base &= 0xFFFFFFFFUL;
	b_base &= 0xFFFFFFFFUL;
	a_last = (a_size - 1UL > 0xFFFFFFFFUL - a_base) ? 0xFFFFFFFFUL : (a_base + a_size - 1UL);
	b_last = (b_size - 1UL > 0xFFFFFFFFUL - b_base) ? 0xFFFFFFFFUL : (b_base + b_size - 1UL);
	return (a_base <= b_last && b_base <= a_last) ? 1 : 0;
}

REBIOS_MTRR_INLINE unsigned long rebios_mtrr_inspect_and_solve(
	const rebios_mtrr_cpu_ops_t *ops,
	unsigned long fb_base,
	unsigned long fb_size,
	unsigned long fb_min_size,
	unsigned long high_end_4g,
	rebios_mtrr_hw_state_t *out)
{
	unsigned long eax = 0UL, ebx = 0UL, ecx = 0UL, edx = 0UL;
	unsigned long cap_lo = 0UL, cap_hi = 0UL;
	unsigned long def_lo = 0UL, def_hi = 0UL;
	unsigned long phys_bits = 36UL;
	unsigned long mask_hi;
	unsigned long found_mask_hi = 0UL;
	int have_mask_hi = 0;
	unsigned long var_cnt;
	unsigned long avail_cnt;
	unsigned long tolud = 0xFFFFFFFFUL;
	unsigned long check_min;
	int fb_in_uc = 0;
	int fb_in_wc = 0;
	unsigned long i;

	if (out != 0)
	{
		unsigned char *zp = (unsigned char *)out;
		unsigned long zi;
		for (zi = 0UL; zi < (unsigned long)sizeof(*out); zi++)
		{
			zp[zi] = 0;
		}
	}
	if (ops == 0 || out == 0 || ops->cpuid == 0 || ops->rdmsr == 0 ||
	    fb_base <= 0x100000UL || (fb_base & 0xFFFUL) != 0UL || fb_size < 0x100000UL)
	{
		return REBIOS_MTRR_ERR_PARAM;
	}

	ops->cpuid(1UL, &eax, &ebx, &ecx, &edx);
	if ((edx & (1UL << 12)) == 0UL)
	{
		return REBIOS_MTRR_ERR_NO_MTRR;
	}

	ops->cpuid(0x80000000UL, &eax, &ebx, &ecx, &edx);
	if (eax >= 0x80000008UL)
	{
		ops->cpuid(0x80000008UL, &eax, &ebx, &ecx, &edx);
		if ((eax & 0xFFUL) >= 32UL && (eax & 0xFFUL) <= 52UL)
		{
			phys_bits = eax & 0xFFUL;
		}
	}
	mask_hi = (phys_bits > 32UL) ? ((1UL << (phys_bits - 32UL)) - 1UL) : 0UL;

	ops->rdmsr(REBIOS_MSR_MTRRCAP, &cap_lo, &cap_hi);
	var_cnt = cap_lo & 0xFFUL;
	if (var_cnt < 2UL || var_cnt > 16UL || (cap_lo & (1UL << 10)) == 0UL)
	{
		return REBIOS_MTRR_ERR_CAP;
	}

	ops->rdmsr(REBIOS_MSR_MTRR_DEF, &def_lo, &def_hi);
	if ((def_lo & REBIOS_MTRR_DEF_E) == 0UL || (def_lo & 0xFFUL) != REBIOS_MTRR_TYPE_WB)
	{
		return REBIOS_MTRR_ERR_DEF_TYPE;
	}

	check_min = (fb_min_size >= 0x1000UL) ? fb_min_size : 0x1000UL;
	if (check_min > fb_size)
	{
		check_min = fb_size;
	}

	for (i = 0UL; i < var_cnt; i++)
	{
		unsigned long b_lo = 0UL, b_hi = 0UL, m_lo = 0UL, m_hi = 0UL;
		unsigned long r_type, r_base, r_size;

		ops->rdmsr(REBIOS_MSR_MTRR_BASE0 + i * 2UL, &b_lo, &b_hi);
		ops->rdmsr(REBIOS_MSR_MTRR_BASE0 + i * 2UL + 1UL, &m_lo, &m_hi);
		if ((m_lo & REBIOS_MTRR_MASK_VALID) == 0UL)
		{
			continue;
		}
		if (!have_mask_hi && (m_lo & 0xFFFFF000UL) != 0UL)
		{
			found_mask_hi = m_hi;
			have_mask_hi = 1;
		}

		r_type = b_lo & 0xFFUL;

		/* Preserve >= 4 GiB entries (skip redundant >= 4 GiB WB when high_end_4g > 1) */
		if (b_hi != 0UL || (m_lo & 0xFFFFF000UL) == 0UL)
		{
			if (r_type == REBIOS_MTRR_TYPE_WB && high_end_4g > 1UL)
			{
				continue;
			}
			if (out->pres_cnt < 16UL)
			{
				out->pres_blo[out->pres_cnt] = b_lo;
				out->pres_bhi[out->pres_cnt] = b_hi;
				out->pres_mlo[out->pres_cnt] = m_lo;
				out->pres_mhi[out->pres_cnt] = m_hi;
				out->pres_cnt++;
			}
			continue;
		}

		r_base = b_lo & 0xFFFFF000UL;
		r_size = rebios_mtrr_mask_to_size(m_lo);
		if (r_size == 0UL || (r_size & (r_size - 1UL)) != 0UL)
		{
			return REBIOS_MTRR_ERR_BAD_MASK;
		}

		if (r_type == REBIOS_MTRR_TYPE_UC)
		{
			if (r_base >= 0x10000000UL && r_base < tolud)
			{
				tolud = r_base;
			}
			if (fb_base >= r_base && (fb_base - r_base) < r_size)
			{
				fb_in_uc = 1;
			}
		}
		else if (r_type == REBIOS_MTRR_TYPE_WB)
		{
			/* Redundant with DEF_TYPE=WB (and Plan 1/2 emits [0, tolud) WB) */
			continue;
		}
		else if (r_type == REBIOS_MTRR_TYPE_WC)
		{
			if (fb_base >= r_base && (fb_base - r_base) < r_size &&
			    (r_size - (fb_base - r_base)) >= check_min)
			{
				fb_in_wc = 1;
			}
			else if (out->pres_cnt < 16UL)
			{
				out->pres_blo[out->pres_cnt] = b_lo;
				out->pres_bhi[out->pres_cnt] = b_hi;
				out->pres_mlo[out->pres_cnt] = m_lo;
				out->pres_mhi[out->pres_cnt] = m_hi;
				out->pres_cnt++;
			}
		}
		else
		{
			/* WP / WT (e.g. SPI ROM at 0xFF000000): preserve if disjoint from FB */
			if (rebios_mtrr_ranges_overlap32(fb_base, fb_size, r_base, r_size))
			{
				return REBIOS_MTRR_ERR_CONFLICT;
			}
			if (out->pres_cnt < 16UL)
			{
				out->pres_blo[out->pres_cnt] = b_lo;
				out->pres_bhi[out->pres_cnt] = b_hi;
				out->pres_mlo[out->pres_cnt] = m_lo;
				out->pres_mhi[out->pres_cnt] = m_hi;
				out->pres_cnt++;
			}
		}
	}

	if (have_mask_hi)
	{
		mask_hi = found_mask_hi;
	}

	out->var_cnt = var_cnt;
	out->def_lo = def_lo;
	out->mask_hi = mask_hi;
	out->tolud = tolud;

	if (fb_in_wc && !fb_in_uc)
	{
		out->already_wc = 1;
		out->chosen_cov = check_min;
		return REBIOS_MTRR_OK;
	}

	if (!fb_in_uc || tolud == 0UL || tolud == 0xFFFFFFFFUL || fb_base < tolud)
	{
		return REBIOS_MTRR_ERR_NOT_IN_UC;
	}

	avail_cnt = (var_cnt > out->pres_cnt) ? (var_cnt - out->pres_cnt) : 0UL;
	if (avail_cnt < 2UL ||
	    !rebios_mtrr_solve_with_fallback_ex(tolud, fb_base, fb_size, fb_min_size,
	                                        avail_cnt, high_end_4g, mask_hi,
	                                        &out->plan, &out->chosen_cov))
	{
		return REBIOS_MTRR_ERR_NO_SOL;
	}

	return REBIOS_MTRR_OK;
}

REBIOS_MTRR_INLINE void rebios_mtrr_program_cpu(
	const rebios_mtrr_cpu_ops_t *ops,
	const rebios_mtrr_hw_state_t *st)
{
	unsigned long saved_cr0 = 0UL;
	unsigned long saved_cr4 = 0UL;
	unsigned long var_cnt;
	unsigned long i;

	if (ops == 0 || ops->wrmsr == 0 || st == 0 || st->already_wc)
	{
		return;
	}

	var_cnt = st->var_cnt;
	if (var_cnt > 16UL)
	{
		var_cnt = 16UL;
	}

	if (ops->enter_no_cache != 0)
	{
		saved_cr0 = ops->enter_no_cache(&saved_cr4);
	}

	ops->wrmsr(REBIOS_MSR_MTRR_DEF, st->def_lo & ~REBIOS_MTRR_DEF_E, 0UL);
	for (i = 0UL; i < var_cnt; i++)
	{
		if (i < st->plan.count)
		{
			unsigned long mask_lo = rebios_mtrr_entry_mask_lo(&st->plan, i);
			unsigned long mask_hi_i = rebios_mtrr_entry_mask_hi(&st->plan, i, st->mask_hi);
			ops->wrmsr(REBIOS_MSR_MTRR_BASE0 + i * 2UL,
			           st->plan.base[i] | st->plan.type[i],
			           st->plan.base_hi[i]);
			ops->wrmsr(REBIOS_MSR_MTRR_BASE0 + i * 2UL + 1UL, mask_lo, mask_hi_i);
		}
		else if ((i - st->plan.count) < st->pres_cnt)
		{
			unsigned long pi = i - st->plan.count;
			ops->wrmsr(REBIOS_MSR_MTRR_BASE0 + i * 2UL, st->pres_blo[pi], st->pres_bhi[pi]);
			ops->wrmsr(REBIOS_MSR_MTRR_BASE0 + i * 2UL + 1UL, st->pres_mlo[pi], st->pres_mhi[pi]);
		}
		else
		{
			ops->wrmsr(REBIOS_MSR_MTRR_BASE0 + i * 2UL + 1UL, 0UL, 0UL);
			ops->wrmsr(REBIOS_MSR_MTRR_BASE0 + i * 2UL, 0UL, 0UL);
		}
	}
	ops->wrmsr(REBIOS_MSR_MTRR_DEF,
	           (st->def_lo & REBIOS_MTRR_DEF_FE) | REBIOS_MTRR_DEF_E | st->plan.def_type,
	           0UL);

	if (ops->leave_no_cache != 0)
	{
		ops->leave_no_cache(saved_cr0, saved_cr4);
	}
}

/* Clear PCD (0x10) and PWT (0x08) on 32-bit non-PAE x86 page tables mapping
 * [lin_base, lin_base + byte_len) -> [phys_base, phys_base + byte_len), so
 * Intel PAT[0]=WB combines with MTRR=WC to yield Write-Combining (WC) instead
 * of PAT[2/3]=UC overriding the WC MTRR. Strictly verifies physical frame
 * match on every PDE/PTE before clearing bits [4:3]. */
typedef struct _rebios_mtrr_pte32_ops_t
{
	void *ctx;
	volatile unsigned long *(*get_pd_va)(void *ctx);
	volatile unsigned long *(*get_pt_va)(void *ctx, unsigned long pde, unsigned long va);
	void (*invlpg)(void *ctx, unsigned long va);
} rebios_mtrr_pte32_ops_t;

REBIOS_MTRR_INLINE unsigned long rebios_mtrr_clear_ptes32(
	const rebios_mtrr_pte32_ops_t *ops,
	unsigned long cr4_val,
	unsigned long lin_base,
	unsigned long phys_base,
	unsigned long byte_len,
	unsigned long *pte_before_out,
	unsigned long *pte_after_out)
{
	volatile unsigned long *pd_va;
	unsigned long off;
	unsigned long fixed = 0UL;
	int recorded_before = 0;

	if (pte_before_out != 0) *pte_before_out = 0UL;
	if (pte_after_out != 0) *pte_after_out = 0UL;

	if (ops == 0 || ops->get_pd_va == 0 || ops->get_pt_va == 0 ||
	    lin_base == 0UL || lin_base == 0xFFFFFFFFUL ||
	    (lin_base & 0xFFFUL) != 0UL || (phys_base & 0xFFFUL) != 0UL ||
	    byte_len < 0x1000UL || (cr4_val & 0x20UL) != 0UL)
	{
		return 0UL;
	}

	pd_va = ops->get_pd_va(ops->ctx);
	if (pd_va == 0)
	{
		return 0UL;
	}

	for (off = 0UL; off + 0x1000UL <= byte_len; off += 0x1000UL)
	{
		unsigned long va = (lin_base + off) & 0xFFFFFFFFUL;
		unsigned long pa = (phys_base + off) & 0xFFFFFFFFUL;
		unsigned long pde_idx = (va >> 22) & 0x3FFUL;
		unsigned long pde = pd_va[pde_idx];

		if ((pde & 1UL) == 0UL)
		{
			continue;
		}
		if ((pde & 0x80UL) != 0UL)
		{
			/* 4 MiB PSE large page */
			if ((pde & 0xFFC00000UL) != (pa & 0xFFC00000UL))
			{
				continue;
			}
			if (!recorded_before)
			{
				if (pte_before_out != 0) *pte_before_out = pde;
				recorded_before = 1;
			}
			if ((pde & 0x18UL) != 0UL)
			{
				unsigned long new_pde = pde & ~0x18UL;
				pd_va[pde_idx] = new_pde;
				if (ops->invlpg != 0) ops->invlpg(ops->ctx, va);
				if (pte_after_out != 0 && *pte_after_out == 0UL) *pte_after_out = new_pde;
				fixed++;
			}
		}
		else
		{
			volatile unsigned long *pt_va = ops->get_pt_va(ops->ctx, pde, va);
			unsigned long pte_idx = (va >> 12) & 0x3FFUL;
			unsigned long pte;

			if (pt_va == 0)
			{
				continue;
			}
			pte = pt_va[pte_idx];
			if ((pte & 1UL) == 0UL || (pte & 0xFFFFF000UL) != pa)
			{
				continue;
			}
			if (!recorded_before)
			{
				if (pte_before_out != 0) *pte_before_out = pte;
				recorded_before = 1;
			}
			if ((pte & 0x18UL) != 0UL)
			{
				unsigned long new_pte = pte & ~0x18UL;
				pt_va[pte_idx] = new_pte;
				if (ops->invlpg != 0) ops->invlpg(ops->ctx, va);
				if (pte_after_out != 0 && *pte_after_out == 0UL) *pte_after_out = new_pte;
				fixed++;
			}
		}
	}

	return fixed;
}

#endif /* _REBIOS_MTRR_H_ */
