/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ctxguard.c - Hardened lazy #NM (vector 7) + SMP APIC NMI SIMD context guard
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors
 *
 * Improvements over upstream WINSIMD 1.2:
 *   1. O(1) 2048-bucket hash index + O(1) free-list over CG_SLOT[], replacing
 *      upstream's O(nslots) linear scans on every #NM fault and thread exit.
 *   2. Dual xAPIC MMIO + x2APIC (MSR 0x830) IPI delivery using live hardware
 *      destination APIC IDs (supports non-contiguous Gemini Lake / Alder Lake-N
 *      E-core APIC IDs and x2APIC firmware posture).
 *   3. Atomic per-CPU pending_nmi counter + race-free flush_req flag so
 *      concurrent or already-satisfied cross-CPU spill NMIs are always consumed
 *      cleanly via IRETD without leaking into HalHandleNMI (STOP 0x80).
 */

#include "ilf.h"
#include "lowlevel.h"
#include "ctxguard.h"

typedef struct _CG_SLOT {
    ILF_UPTR thread;      /* 0 = free */
    ILF_U32  stamp;       /* monotonic clock at last save/load */
    ILF_S32  next_hash;   /* hash bucket chain (-1 = end) or free list next */
    ILF_U8  *area;        /* 64-byte aligned register save area */
} CG_SLOT;

/* Shared with assembly hooks */
ILF_U32          cg_mask_lo;
ILF_U32          cg_mask_hi;
ILF_U32          cg_use_xsave;
ILF_U32          cg_armed;
ILF_UPTR         cg_orig_nm;
ILF_U8           cg_apic_index[256];
ILF_U32          cg_apic_id[CG_MAX_CPUS];
ILF_U32          cg_x2apic;
volatile ILF_U32 *cg_apic;
CG_STATUS        g_cg;

static CG_SLOT  *slots;
static ILF_U32   nslots;
static ILF_U32   area_size;
static ILF_U32   cg_clock;
static ILF_U32   live_slots;
static ILF_S32   free_head;
static ILF_S32   hash_head[CG_HASH_BUCKETS];
static ILF_U8   *init_area;

static volatile ILF_UPTR owner[CG_MAX_CPUS];
static volatile ILF_U32  flush_req[CG_MAX_CPUS];
static volatile ILF_U32  inguard[CG_MAX_CPUS];
static volatile ILF_S32  pending_nmi[CG_MAX_CPUS];
static ILF_U32           ncpus = 1u;
static volatile ILF_U32  cg_lock;

/* ---- Portable atomic primitives (MinGW GCC, Clang, Host GCC, Open Watcom) ---- */

#if defined(__WATCOMC__)

static void lock_acquire(void)
{
    /* Win9x is strictly uniprocessor and runs #NM with CLI, so a simple xchg
       spinlock is both valid and minimal under wcc386. */
    while (cg_lock != 0u) {
    }
    cg_lock = 1u;
}

static void lock_release(void)
{
    cg_lock = 0u;
}

static void atomic_inc_s32(volatile ILF_S32 *p)
{
    (*p)++;
}

static int atomic_dec_if_pos_s32(volatile ILF_S32 *p)
{
    if (*p > 0) {
        (*p)--;
        return 1;
    }
    return 0;
}

#elif defined(ILF_HOST_TEST)

static void lock_acquire(void)
{
    while (__atomic_exchange_n(&cg_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
    }
}

static void lock_release(void)
{
    __atomic_store_n(&cg_lock, 0u, __ATOMIC_RELEASE);
}

static void atomic_inc_s32(volatile ILF_S32 *p)
{
    (void)__atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST);
}

static int atomic_dec_if_pos_s32(volatile ILF_S32 *p)
{
    ILF_S32 cur = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    while (cur > 0) {
        if (__atomic_compare_exchange_n(p, &cur, cur - 1, 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            return 1;
        }
    }
    return 0;
}

#else /* GCC / Clang x86 & x86_64 kernel builds */

static void lock_acquire(void)
{
    ILF_U32 v;
    do {
        v = 1u;
        __asm__ __volatile__("xchgl %0, %1" : "+r"(v), "+m"(cg_lock) : : "memory");
        if (v) {
            __asm__ __volatile__("pause" : : : "memory");
        }
    } while (v != 0u);
}

static void lock_release(void)
{
    __asm__ __volatile__("" : : : "memory");
    cg_lock = 0u;
}

static void atomic_inc_s32(volatile ILF_S32 *p)
{
    __asm__ __volatile__("lock incl %0" : "+m"(*p) : : "memory", "cc");
}

static int atomic_dec_if_pos_s32(volatile ILF_S32 *p)
{
    ILF_S32 cur = *p;
    while (cur > 0) {
        ILF_S32 prev = cur;
        ILF_S32 want = cur - 1;
        __asm__ __volatile__("lock cmpxchgl %2, %1"
                             : "=a"(cur), "+m"(*p)
                             : "r"(want), "0"(prev)
                             : "memory", "cc");
        if (cur == prev) {
            return 1;
        }
    }
    return 0;
}

#endif

static void cg_zero(ILF_U8 *p, ILF_U32 n)
{
    while (n--) {
        *p++ = 0;
    }
}

void ILF_CDECL cg_reset_state(void)
{
    ILF_U32 i;
    cg_mask_lo = 0u;
    cg_mask_hi = 0u;
    cg_use_xsave = 0u;
    cg_armed = 0u;
    cg_orig_nm = 0u;
    cg_x2apic = 0u;
    cg_apic = NULL;
    slots = NULL;
    nslots = 0u;
    area_size = 0u;
    cg_clock = 0u;
    live_slots = 0u;
    free_head = -1;
    init_area = NULL;
    ncpus = 1u;
    cg_lock = 0u;
    cg_zero((ILF_U8 *)&g_cg, (ILF_U32)sizeof(g_cg));
    for (i = 0u; i < 256u; i++) {
        cg_apic_index[i] = 0u;
    }
    for (i = 0u; i < CG_MAX_CPUS; i++) {
        cg_apic_id[i] = 0u;
        owner[i] = 0u;
        flush_req[i] = 0u;
        inguard[i] = 0u;
        pending_nmi[i] = 0;
    }
    for (i = 0u; i < CG_HASH_BUCKETS; i++) {
        hash_head[i] = -1;
    }
}

/* ---- O(1) Hash Table & Free-List Helpers (caller holds cg_lock) ---- */

static ILF_U32 cg_hash(ILF_UPTR t)
{
#if ILF_X64 || defined(ILF_HOST_TEST)
    ILF_U32 v = (ILF_U32)t ^ (ILF_U32)((ILF_U64)t >> 16) ^ (ILF_U32)((ILF_U64)t >> 32);
#else
    ILF_U32 v = (ILF_U32)t ^ ((ILF_U32)t >> 16);
#endif
    return ((v * 2654435761u) >> 21) & (CG_HASH_BUCKETS - 1u);
}

static ILF_S32 slot_index(const CG_SLOT *s)
{
    return (ILF_S32)(s - slots);
}

static void hash_insert(ILF_S32 idx)
{
    ILF_U32 b = cg_hash(slots[idx].thread);
    slots[idx].next_hash = hash_head[b];
    hash_head[b] = idx;
}

static void hash_remove(ILF_S32 idx, ILF_UPTR t)
{
    ILF_U32 b = cg_hash(t);
    ILF_S32 *pp = &hash_head[b];
    while (*pp >= 0) {
        if (*pp == idx) {
            *pp = slots[idx].next_hash;
            slots[idx].next_hash = -1;
            return;
        }
        pp = &slots[*pp].next_hash;
    }
}

static CG_SLOT *find_slot(ILF_UPTR t)
{
    ILF_S32 idx = hash_head[cg_hash(t)];
    while (idx >= 0) {
        if (slots[idx].thread == t) {
            return &slots[idx];
        }
        idx = slots[idx].next_hash;
    }
    return NULL;
}

static int loaded_somewhere(ILF_UPTR t)
{
    ILF_U32 i;
    for (i = 0u; i < ncpus; i++) {
        if (owner[i] == t) {
            return 1;
        }
    }
    return 0;
}

static CG_SLOT *take_slot(ILF_UPTR t)
{
    CG_SLOT *s = NULL;
    ILF_S32 idx;

    if (free_head >= 0) {
        idx = free_head;
        free_head = slots[idx].next_hash;
        s = &slots[idx];
        live_slots++;
    } else {
        ILF_U32 i, best_age = 0u;
        for (i = 0u; i < nslots; i++) {
            ILF_U32 age;
            if (loaded_somewhere(slots[i].thread)) {
                continue;
            }
            age = cg_clock - slots[i].stamp;
            if (!s || age > best_age) {
                best_age = age;
                s = &slots[i];
            }
        }
        if (!s) {
            return NULL;
        }
        hash_remove(slot_index(s), s->thread);
        g_cg.reused++;
    }

    cg_zero(s->area, area_size);
    if (cg_use_xsave) {
        *(ILF_U32 *)(s->area + 24) = 0x1F80u;
    } else {
        *(ILF_U32 *)(s->area + 128) = 0x1F80u;
    }
    s->thread = t;
    s->next_hash = -1;
    hash_insert(slot_index(s));
    return s;
}

/* ---- Setup & Planning ---- */

ILF_U32 ILF_CDECL cg_plan(const ILF_CPU_INFO *ci, ILF_U32 *bytes_per_slot)
{
    ILF_U32 m_lo = 0u;
    ILF_U32 r[4];

    g_cg.version = CG_VERSION;
    g_cg.size = (ILF_U32)sizeof(g_cg);
    g_cg.magic = CG_MAGIC;

    if (ci->disp_sse == ILF_DISP_DRIVER_ENABLED) {
        m_lo |= (ILF_U32)ILF_XCR0_SSE;
    }
    if (ci->disp_avx == ILF_DISP_DRIVER_ENABLED) {
        m_lo |= ((ILF_U32)ci->xcr0) &
                (ILF_U32)(ILF_XCR0_AVX | ILF_XCR0_OPMASK | ILF_XCR0_ZMM_HI | ILF_XCR0_ZMM_HI16);
    }
    if (!m_lo) {
        *bytes_per_slot = 0u;
        return 0u;
    }

    if ((ci->cr4_after & ILF_CR4_OSXSAVE) && (ci->features & ILF_FEAT_XSAVE)) {
        cg_use_xsave = 1u;
        ilf_cpuid(0x0Du, 0u, r);
        area_size = r[1];
        if (area_size < 576u) {
            area_size = 576u;
        }
        if ((m_lo & (ILF_U32)ILF_XCR0_AVX) && area_size < 832u) {
            area_size = 832u;
        }
    } else {
        if (m_lo & ~(ILF_U32)ILF_XCR0_SSE) {
            *bytes_per_slot = 0u;
            return 0u;
        }
        cg_use_xsave = 0u;
        area_size = 144u;
    }

    area_size = (area_size + 63u) & ~63u;
    cg_mask_lo = m_lo;
    cg_mask_hi = 0u;
    g_cg.components_lo = cg_mask_lo;
    g_cg.components_hi = cg_mask_hi;
    *bytes_per_slot = area_size + (ILF_U32)sizeof(CG_SLOT);
    return 1u;
}

int ILF_CDECL cg_setup(void *memory, ILF_U32 bytes)
{
    ILF_U8 *p;
    ILF_U32 align_pad, usable, i;

    if (!memory || !area_size) {
        return 0;
    }
    p = (ILF_U8 *)(((ILF_UPTR)memory + 63u) & ~(ILF_UPTR)63u);
    align_pad = (ILF_U32)(p - (ILF_U8 *)memory);
    if (bytes <= align_pad) {
        return 0;
    }
    usable = bytes - align_pad;
    if (usable < 4u * (area_size + (ILF_U32)sizeof(CG_SLOT))) {
        return 0;
    }

    init_area = p;
    p += area_size;
    usable -= area_size;

    nslots = usable / (area_size + (ILF_U32)sizeof(CG_SLOT));
    if (nslots > 4096u) {
        nslots = 4096u;
    }
    slots = (CG_SLOT *)p;
    p += ((nslots * (ILF_U32)sizeof(CG_SLOT)) + 63u) & ~63u;
    while (nslots > 0u && ((ILF_UPTR)p + (ILF_UPTR)nslots * (ILF_UPTR)area_size) > ((ILF_UPTR)memory + (ILF_UPTR)bytes)) {
        nslots--;
    }
    if (nslots < 2u) {
        return 0;
    }

    for (i = 0u; i < CG_HASH_BUCKETS; i++) {
        hash_head[i] = -1;
    }
    for (i = 0u; i < CG_MAX_CPUS; i++) {
        owner[i] = 0u;
        flush_req[i] = 0u;
        inguard[i] = 0u;
        pending_nmi[i] = 0;
    }

    cg_zero(p, nslots * area_size);
    for (i = 0u; i < nslots; i++) {
        slots[i].thread = 0u;
        slots[i].stamp = 0u;
        slots[i].next_hash = (i + 1u < nslots) ? (ILF_S32)(i + 1u) : -1;
        slots[i].area = p + i * area_size;
    }
    free_head = 0;
    live_slots = 0u;
    cg_clock = 0u;

    cg_zero(init_area, area_size);
    if (cg_use_xsave) {
        *(ILF_U32 *)(init_area + 24) = 0x1F80u;
    } else {
        *(ILF_U32 *)(init_area + 128) = 0x1F80u;
    }

    g_cg.slots = nslots;
    return 1;
}

/* ---- Runtime #NM, SMP NMI Spill, and Thread Exit ---- */

static void store_owner(ILF_U32 me)
{
    CG_SLOT *s;
    ILF_UPTR cur = owner[me];
    if (!cur) {
        return;
    }
    s = find_slot(cur);
    if (!s) {
        s = take_slot(cur);
    }
    if (s) {
        cg_save(s->area);
        s->stamp = cg_clock;
    } else {
        g_cg.lost++;
    }
    owner[me] = 0u;
}

static void serve_request(ILF_U32 me)
{
    if (!flush_req[me]) {
        return;
    }
    lock_acquire();
    if (owner[me] != 0u) {
        cg_clock++;
        store_owner(me);
        g_cg.flushes++;
    }
    flush_req[me] = 0u;
    lock_release();
}

#if defined(ILF_HOST_TEST)
extern void host_mock_send_nmi(ILF_U32 target_cpu);
#endif

static void send_nmi(ILF_U32 cpu)
{
    ILF_U32 n;
    if (cpu >= ncpus) {
        return;
    }
#if defined(ILF_HOST_TEST)
    atomic_inc_s32(&pending_nmi[cpu]);
    host_mock_send_nmi(cpu);
    (void)n;
#else
    if (cg_x2apic) {
        atomic_inc_s32(&pending_nmi[cpu]);
        /* IA32_X2APIC_ICR (0x830): dest in EDX, NMI (4<<8) | Assert (1<<14) in EAX */
        cg_wrmsr(0x830u, (4u << 8) | (1u << 14), cg_apic_id[cpu]);
        return;
    }
    if (!cg_apic) {
        return;
    }
    for (n = 0u; n < 1000000u && (cg_apic[0x300u / 4u] & (1u << 12)); n++) {
    }
    atomic_inc_s32(&pending_nmi[cpu]);
    cg_apic[0x310u / 4u] = (cg_apic_id[cpu] & 0xFFu) << 24;
    cg_apic[0x300u / 4u] = (4u << 8) | (1u << 14);
#endif
}

/* Called from IDT vector 7 (#NM) hook with interrupts disabled and CR0.TS=0. */
void ILF_CDECL cg_on_nm(ILF_UPTR thread)
{
    CG_SLOT *s;
    ILF_U32 me = (ncpus > 1u) ? cg_cpu_index() : 0u;
    ILF_U32 j, spin, resend;

    if (!thread || me >= ncpus) {
        return;
    }
    if (owner[me] == thread) {
        return;
    }

    inguard[me] = 1u;
    for (;;) {
        ILF_U32 remote = 0xFFFFFFFFu;
        lock_acquire();
        for (j = 0u; j < ncpus; j++) {
            if (j != me && owner[j] == thread) {
                remote = j;
                break;
            }
        }
        if (remote == 0xFFFFFFFFu) {
            break; /* keep cg_lock */
        }
        flush_req[remote] = 1u;
        lock_release();

        send_nmi(remote);
        g_cg.migrations++;

        for (spin = 0u, resend = 0u; owner[remote] == thread; spin++) {
            if (flush_req[me]) {
                serve_request(me);
            }
#if defined(ILF_HOST_TEST)
            host_mock_send_nmi(remote);
#endif
            if (spin == 2000000u) {
                if (++resend > 50u) {
                    lock_acquire();
                    if (owner[remote] == thread) {
                        owner[remote] = 0u;
                        g_cg.lost++;
                    }
                    lock_release();
                    break;
                }
                spin = 0u;
                flush_req[remote] = 1u;
                send_nmi(remote);
            }
        }
    }

    cg_clock++;
    g_cg.swaps++;
    store_owner(me);
    flush_req[me] = 0u;

    s = find_slot(thread);
    if (s) {
        cg_restore(s->area);
        s->stamp = cg_clock;
    } else {
        cg_restore(init_area);
    }
    owner[me] = thread;

    lock_release();
    inguard[me] = 0u;
}

/* Called from IDT vector 2 (NMI) hook. Returns 1 if synthetic spill NMI. */
ILF_U32 ILF_CDECL cg_on_nmi(void)
{
    ILF_U32 me, cr0;
    if (ncpus < 2u) {
        return 0u;
    }
    me = cg_cpu_index();
    if (me >= ncpus) {
        return 0u;
    }
    if (!atomic_dec_if_pos_s32(&pending_nmi[me])) {
        return 0u; /* genuine hardware NMI -> chain to OS NMI handler */
    }
    if (inguard[me]) {
        /* This CPU is already inside cg_on_nm or cg_thread_exit and will
           service flush_req[me] directly without re-entering cg_lock. */
        return 1u;
    }
    cr0 = cg_clts();
    serve_request(me);
    cg_set_cr0(cr0);
    return 1u;
}

void ILF_CDECL cg_thread_exit(ILF_UPTR thread)
{
    CG_SLOT *s;
    ILF_U32 i, me, cr0;
    ILF_UPTR fl;

    if (!cg_armed || !thread) {
        return;
    }
    fl = ilf_save_irq();
    me = (ncpus > 1u) ? cg_cpu_index() : 0u;
    if (me >= ncpus) {
        me = 0u;
    }
    inguard[me] = 1u;
    lock_acquire();

    s = find_slot(thread);
    if (s) {
        ILF_S32 idx = slot_index(s);
        hash_remove(idx, thread);
        s->thread = 0u;
        s->next_hash = free_head;
        free_head = idx;
        if (live_slots > 0u) {
            live_slots--;
        }
        g_cg.released++;
    }
    for (i = 0u; i < ncpus; i++) {
        if (owner[i] == thread) {
            owner[i] = 0u;
        }
    }

    lock_release();
    inguard[me] = 0u;
    if (flush_req[me]) {
        cr0 = cg_clts();
        serve_request(me);
        cg_set_cr0(cr0);
    }
    ilf_restore_irq(fl);
}

ILF_U32 ILF_CDECL cg_active_slots(void)
{
    return live_slots;
}

void ILF_CDECL cg_set_cpus(ILF_U32 n)
{
    if (n < 1u) {
        ncpus = 1u;
    } else if (n > CG_MAX_CPUS) {
        ncpus = CG_MAX_CPUS;
    } else {
        ncpus = n;
    }
}

void ILF_CDECL cg_mark_armed(ILF_U32 cpus)
{
    g_cg.cpus = cpus;
    g_cg.flags = CG_FLAG_ACTIVE |
                 ((cg_mask_lo & (ILF_U32)ILF_XCR0_SSE) ? CG_FLAG_XMM : 0u) |
                 ((cg_mask_lo & (ILF_U32)ILF_XCR0_AVX) ? CG_FLAG_YMM : 0u) |
                 ((cg_mask_lo & (ILF_U32)(ILF_XCR0_OPMASK | ILF_XCR0_ZMM_HI | ILF_XCR0_ZMM_HI16)) ? CG_FLAG_ZMM : 0u);
    cg_armed = 1u;
}
