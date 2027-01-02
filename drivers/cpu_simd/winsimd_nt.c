/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * winsimd_nt.c - Windows NT 4.0, Windows 2000 SP4, Windows XP (x86), and
 *                Windows XP Professional x64 Edition kernel driver for WINSIMD
 *
 * Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
 * Copyright (C) 2026 ReBIOS Retro Drivers contributors
 *
 * Strictly isolated GPL-3.0 standalone component:
 *   - Compiles without -Icommon / -Icommon/hwcore and without common CRT/OSAL objects.
 *   - Uses direct whitelisted ntoskrnl.exe & hal.dll imports (no kernel MZ page scan).
 *   - Executes per-CPU CR4/XCR0 setup, IDT hooking, and rollback via targeted KDPCs.
 *   - Supports both xAPIC MMIO and x2APIC MSR cross-CPU spill NMIs.
 *   - Exposes \\.\WINSIMD (ILF_IOCTL_QUERY + ILF_IOCTL_QUERY_GUARD) and publishes
 *     HKLM\SYSTEM\CurrentControlSet\Services\winsimd (+ volatile Runtime subkey).
 */

#include <ntddk.h>

#include "ilf.h"
#include "lowlevel.h"
#include "ctxguard.h"

/* Documented ntoskrnl.exe exports present from NT 4.0 through XP x64 */
NTSYSAPI NTSTATUS NTAPI ZwCreateKey(
    PHANDLE KeyHandle,
    ACCESS_MASK DesiredAccess,
    POBJECT_ATTRIBUTES ObjectAttributes,
    ULONG TitleIndex,
    PUNICODE_STRING Class,
    ULONG CreateOptions,
    PULONG Disposition);

NTSYSAPI NTSTATUS NTAPI ZwOpenKey(
    PHANDLE KeyHandle,
    ACCESS_MASK DesiredAccess,
    POBJECT_ATTRIBUTES ObjectAttributes);

NTSYSAPI NTSTATUS NTAPI ZwQueryValueKey(
    HANDLE KeyHandle,
    PUNICODE_STRING ValueName,
    KEY_VALUE_INFORMATION_CLASS KeyValueInformationClass,
    PVOID KeyValueInformation,
    ULONG Length,
    PULONG ResultLength);

NTSYSAPI NTSTATUS NTAPI ZwSetValueKey(
    HANDLE KeyHandle,
    PUNICODE_STRING ValueName,
    ULONG TitleIndex,
    ULONG Type,
    PVOID Data,
    ULONG DataSize);

typedef VOID (NTAPI *PWINSIMD_CREATE_THREAD_NOTIFY_ROUTINE)(
    HANDLE ProcessId,
    HANDLE ThreadId,
    BOOLEAN Create);

NTSYSAPI NTSTATUS NTAPI PsSetCreateThreadNotifyRoutine(
    PWINSIMD_CREATE_THREAD_NOTIFY_ROUTINE NotifyRoutine);

/* Freestanding memory helpers so GCC -O2 needs zero CRT imports/objects */
void * ILF_CDECL memcpy(void *dst, const void *src, size_t n);
void * ILF_CDECL memset(void *dst, int c, size_t n);

void * ILF_CDECL memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void * ILF_CDECL memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned char v = (unsigned char)c;
    while (n--) {
        *d++ = v;
    }
    return dst;
}

static ILF_CPU_INFO g_ilf;

#if !ILF_X64
#pragma pack(push, 1)
struct {
    ILF_U32 offset;
    ILF_U16 selector;
} cg_orig_nmi_far;
#pragma pack(pop)

#define WINSIMD_DPC_APPLY    1u
#define WINSIMD_DPC_HOOK     2u
#define WINSIMD_DPC_ROLLBACK 3u

typedef struct _WINSIMD_DPC_SYNC {
    KDPC          dpcs[CG_MAX_CPUS];
    volatile LONG done;
    ILF_U32       phase;
    int           os_saves_xmm;
    ILF_U32       num_cpus;
    ILF_U32       nm_handler[CG_MAX_CPUS];
    ILF_U32       nm_type[CG_MAX_CPUS];
    ILF_U32       cpu_ok[CG_MAX_CPUS];
} WINSIMD_DPC_SYNC;

static WINSIMD_DPC_SYNC g_sync;
static PVOID            g_slot_mem;
static PVOID            g_apic_mmio;

static void winsimd_atomic_inc(volatile LONG *p)
{
    __asm__ __volatile__("lock incl %0" : "+m"(*p) : : "memory", "cc");
}

static void winsimd_hook_nmi_local(void)
{
    ILF_U32 g[2];
    ILF_U32 h = (ILF_U32)(ILF_UPTR)cg_nmi_hook;

    cg_idt_read8(2u, g);
    if (!cg_orig_nmi_far.selector) {
        ILF_U32 gate_type = (g[1] >> 8) & 0x1Fu;
        cg_orig_nmi_far.selector = (ILF_U16)(g[0] >> 16);
        cg_orig_nmi_far.offset = (gate_type == 5u)
                                 ? 0u
                                 : ((g[0] & 0xFFFFu) | (g[1] & 0xFFFF0000u));
    }
    cg_idt_write8(2u, (0x0008u << 16) | (h & 0xFFFFu), (h & 0xFFFF0000u) | 0x8E00u);
}

static void winsimd_run_cpu_action(ILF_U32 cpu)
{
    if (cpu >= CG_MAX_CPUS) {
        return;
    }
    if (g_sync.phase == WINSIMD_DPC_APPLY) {
        ILF_U32 init_id, dest_id, hi = 0u, h = 0u, type;
        (void)ilf_apply_policy_ex(&g_ilf, g_sync.os_saves_xmm, 0);
        init_id = cg_apic_id_now() & 0xFFu;
        cg_apic_index[init_id] = (ILF_U8)cpu;
        if (cg_x2apic) {
            dest_id = cg_rdmsr(0x802u, &hi);
        } else if (cg_apic) {
            dest_id = (cg_apic[0x20u / 4u] >> 24) & 0xFFu;
        } else {
            dest_id = init_id;
        }
        cg_apic_id[cpu] = dest_id;
        type = cg_idt_gate(7u, &h);
        g_sync.nm_handler[cpu] = h;
        g_sync.nm_type[cpu] = type;
        g_sync.cpu_ok[cpu] = 1u;
    } else if (g_sync.phase == WINSIMD_DPC_HOOK) {
        if (g_sync.num_cpus > 1u) {
            winsimd_hook_nmi_local();
        }
        cg_idt_set(7u, (ILF_U32)(ILF_UPTR)cg_nm_hook);
    } else if (g_sync.phase == WINSIMD_DPC_ROLLBACK) {
        ilf_rollback_cpu(&g_ilf);
    }
}

static VOID NTAPI winsimd_cpu_dpc(
    PKDPC Dpc,
    PVOID DeferredContext,
    PVOID SystemArgument1,
    PVOID SystemArgument2)
{
    ILF_U32 cpu = (ILF_U32)(ULONG_PTR)SystemArgument1;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(DeferredContext);
    UNREFERENCED_PARAMETER(SystemArgument2);

    winsimd_run_cpu_action(cpu);
    winsimd_atomic_inc(&g_sync.done);
}

static ILF_U32 winsimd_run_all_cpus(ILF_U32 num_cpus, ILF_U32 phase)
{
    UCHAR queued[CG_MAX_CPUS];
    LONG queued_count = 0;
    ILF_U32 cpu;
    KIRQL old_irql;
    ULONG spins;

    g_sync.phase = phase;
    g_sync.num_cpus = num_cpus;
    g_sync.done = 0;

    if (num_cpus <= 1u) {
        winsimd_run_cpu_action(0u);
        return 1u;
    }

    memset(queued, 0, sizeof(queued));
    old_irql = KfRaiseIrql(DISPATCH_LEVEL);
    for (cpu = 0u; cpu < num_cpus; cpu++) {
        KeInitializeDpc(&g_sync.dpcs[cpu], winsimd_cpu_dpc, NULL);
        KeSetTargetProcessorDpc(&g_sync.dpcs[cpu], (CCHAR)cpu);
        if (KeInsertQueueDpc(&g_sync.dpcs[cpu], (PVOID)(ULONG_PTR)cpu, NULL)) {
            queued[cpu] = 1u;
            queued_count++;
        }
    }
    if (queued_count != (LONG)num_cpus) {
        LONG expected = queued_count;
        for (cpu = 0u; cpu < num_cpus; cpu++) {
            if (queued[cpu] && KeRemoveQueueDpc(&g_sync.dpcs[cpu])) {
                expected--;
            }
        }
        KfLowerIrql(old_irql);
        for (spins = 0u; spins < 200000u && g_sync.done < expected; spins++) {
            KeStallExecutionProcessor(10u);
        }
        return (ILF_U32)g_sync.done;
    }
    KfLowerIrql(old_irql);
    for (spins = 0u; spins < 200000u && g_sync.done < (LONG)num_cpus; spins++) {
        KeStallExecutionProcessor(10u);
    }
    return (ILF_U32)g_sync.done;
}

static VOID NTAPI winsimd_on_thread(HANDLE ProcessId, HANDLE ThreadId, BOOLEAN Create)
{
    UNREFERENCED_PARAMETER(ProcessId);
    UNREFERENCED_PARAMETER(ThreadId);
    if (!Create) {
        cg_thread_exit((ILF_UPTR)cg_current_thread());
    }
}
#endif /* !ILF_X64 */

/* ---- Registry helpers (Services\winsimd & volatile Services\winsimd\Runtime) ---- */

static ILF_U32 winsimd_read_reg_dword(PCWSTR value_name, ILF_U32 dflt)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING kp, vn;
    HANDLE h = NULL;
    UCHAR buf[32];
    ULONG rl = 0u;
    ILF_U32 val = dflt;

    RtlInitUnicodeString(&kp, L"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Services\\winsimd");
    InitializeObjectAttributes(&oa, &kp, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&h, KEY_READ, &oa)) || !h) {
        return dflt;
    }
    RtlInitUnicodeString(&vn, value_name);
    if (NT_SUCCESS(ZwQueryValueKey(h, &vn, KeyValuePartialInformation, buf, sizeof(buf), &rl)) &&
        rl >= 16u) {
        const KEY_VALUE_PARTIAL_INFORMATION *kv = (const KEY_VALUE_PARTIAL_INFORMATION *)buf;
        if (kv->Type == REG_DWORD && kv->DataLength >= sizeof(ILF_U32)) {
            memcpy(&val, kv->Data, sizeof(val));
        }
    }
    ZwClose(h);
    return val;
}

static void winsimd_reg_set_dword(HANDLE h, PCWSTR name, ULONG v)
{
    UNICODE_STRING un;
    RtlInitUnicodeString(&un, name);
    (void)ZwSetValueKey(h, &un, 0u, REG_DWORD, &v, sizeof(v));
}

static void winsimd_publish_status(int selftest_mask)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING kp, vn;
    HANDLE h = NULL;
    ULONG disp = 0u;

    RtlInitUnicodeString(&kp, L"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Services\\winsimd");
    InitializeObjectAttributes(&oa, &kp, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateKey(&h, KEY_ALL_ACCESS, &oa, 0u, NULL, REG_OPTION_NON_VOLATILE, &disp)) && h) {
        RtlInitUnicodeString(&vn, L"Status");
        (void)ZwSetValueKey(h, &vn, 0u, REG_BINARY, &g_ilf, sizeof(g_ilf));
        winsimd_reg_set_dword(h, L"Features",   g_ilf.features);
        winsimd_reg_set_dword(h, L"Cr4Before",  g_ilf.cr4_before);
        winsimd_reg_set_dword(h, L"Cr4After",   g_ilf.cr4_after);
        winsimd_reg_set_dword(h, L"Xcr0Lo",     (ULONG)g_ilf.xcr0);
        winsimd_reg_set_dword(h, L"Xcr0Hi",     (ULONG)(g_ilf.xcr0 >> 32));
        winsimd_reg_set_dword(h, L"DispMmx",    (ULONG)g_ilf.disp_mmx);
        winsimd_reg_set_dword(h, L"DispSse",    (ULONG)g_ilf.disp_sse);
        winsimd_reg_set_dword(h, L"DispAvx",    (ULONG)g_ilf.disp_avx);
        winsimd_reg_set_dword(h, L"DispAvx512", (ULONG)g_ilf.disp_avx512);
        winsimd_reg_set_dword(h, L"XsaveSize",  g_ilf.xsave_area_size);
        winsimd_reg_set_dword(h, L"SafeMode",   g_ilf.safe_mode);
        winsimd_reg_set_dword(h, L"SelfTest",   (ULONG)selftest_mask);
        ZwClose(h);
    }

    h = NULL;
    RtlInitUnicodeString(&kp, L"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Services\\winsimd\\Runtime");
    InitializeObjectAttributes(&oa, &kp, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateKey(&h, KEY_ALL_ACCESS, &oa, 0u, NULL, REG_OPTION_VOLATILE, &disp)) && h) {
        g_cg.size = (ILF_U32)sizeof(g_cg);
        g_cg.magic = CG_MAGIC;
        g_cg.version = CG_VERSION;
        RtlInitUnicodeString(&vn, L"Guard");
        (void)ZwSetValueKey(h, &vn, 0u, REG_BINARY, &g_cg, sizeof(g_cg));
        winsimd_reg_set_dword(h, L"GuardFlags",      g_cg.flags);
        winsimd_reg_set_dword(h, L"GuardComponents", g_cg.components_lo);
        winsimd_reg_set_dword(h, L"GuardReason",     g_cg.reason);
        winsimd_reg_set_dword(h, L"Slots",           g_cg.slots);
        winsimd_reg_set_dword(h, L"Cpus",            g_cg.cpus);
        winsimd_reg_set_dword(h, L"Version",         CG_VERSION);
        ZwClose(h);
    }
}

/* ---- IRP Dispatch for \\.\WINSIMD ---- */

static NTSTATUS NTAPI winsimd_create_close(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0u;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI winsimd_ioctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG out_len = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0u;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (code == ILF_IOCTL_QUERY) {
        if (!buf || out_len < sizeof(ILF_CPU_INFO)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            memcpy(buf, &g_ilf, sizeof(ILF_CPU_INFO));
            info = sizeof(ILF_CPU_INFO);
            st = STATUS_SUCCESS;
        }
    } else if (code == ILF_IOCTL_QUERY_GUARD) {
        if (!buf || out_len < sizeof(CG_STATUS)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            g_cg.size = (ILF_U32)sizeof(g_cg);
            g_cg.magic = CG_MAGIC;
            g_cg.version = CG_VERSION;
            memcpy(buf, &g_cg, sizeof(CG_STATUS));
            info = sizeof(CG_STATUS);
            st = STATUS_SUCCESS;
        }
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

#if !ILF_X64
static void winsimd_abort_and_rollback(ILF_U32 num_cpus, ILF_U32 reason)
{
    if (g_slot_mem) {
        ExFreePool(g_slot_mem);
        g_slot_mem = NULL;
    }
    if (g_apic_mmio) {
        MmUnmapIoSpace(g_apic_mmio, 4096u);
        g_apic_mmio = NULL;
        cg_apic = NULL;
    }
    (void)winsimd_run_all_cpus(num_cpus, WINSIMD_DPC_ROLLBACK);
    g_ilf.cr4 = ilf_read_cr4();
    g_ilf.cr4_after = g_ilf.cr4;
    if (g_ilf.disp_avx == ILF_DISP_DRIVER_ENABLED) {
        g_ilf.disp_avx = ILF_DISP_BLOCKED;
        g_ilf.xcr0 = 0ull;
        g_ilf.xcr0_after = 0ull;
    }
    if (g_ilf.disp_sse == ILF_DISP_DRIVER_ENABLED) {
        g_ilf.disp_sse = ILF_DISP_BLOCKED;
    }
    cg_armed = 0u;
    g_cg.flags = 0u;
    g_cg.slots = 0u;
    g_cg.reason = reason;
}

static void winsimd_init_x86(ILF_U32 avx_policy, ILF_U32 guard_enabled, int *out_selftest)
{
    ILF_U32 num_cpus, done_cpus, per_slot = 0u, i, nm_handler = 0u;
    ILF_U32 want_slots, alloc_bytes;
    int st;

    num_cpus = (ILF_U32)(UCHAR)KeNumberProcessors;
    if (num_cpus < 1u) {
        num_cpus = 1u;
    }
    if (num_cpus > CG_MAX_CPUS) {
        /* Cap AVX/driver-enabled state cleanly if machine exceeds 32 CPUs */
        g_ilf.safe_mode = 1u;
        g_cg.reason = CG_MULTIPROC;
        *out_selftest = 0;
        return;
    }

    g_ilf.safe_mode = avx_policy ? 1u : 0u;
    if (!guard_enabled) {
        /* Never enable unguarded AVX when ContextGuard=0 */
        g_ilf.safe_mode = 1u;
    }

    if (num_cpus > 1u) {
        ILF_U32 hi = 0u;
        ILF_U32 lo = cg_rdmsr(0x1Bu, &hi);
        if (lo & (1u << 11)) {
            if (lo & (1u << 10)) {
                cg_x2apic = 1u;
            } else {
                PHYSICAL_ADDRESS pa;
                pa.u.LowPart = lo & 0xFFFFF000u;
                pa.u.HighPart = (LONG)(hi & 0xFu);
                g_apic_mmio = MmMapIoSpace(pa, 4096u, MmNonCached);
                cg_apic = (volatile ILF_U32 *)g_apic_mmio;
            }
        }
    }

#ifdef WINNT4
    /* Windows NT 4.0 NEVER saves XMM0-7 in ntoskrnl, even if CR4.OSFXSR was
       pre-set by firmware; always require WINSIMD's #NM XMM guard on NT 4.0. */
    g_sync.os_saves_xmm = 0;
    if (!guard_enabled) {
        g_cg.cpus = num_cpus;
        g_cg.reason = CG_DISABLED;
        g_ilf.disp_mmx = (g_ilf.features & ILF_FEAT_MMX) ? ILF_DISP_OS_MANAGED : ILF_DISP_ABSENT;
        g_ilf.disp_sse = (g_ilf.features & ILF_FEAT_SSE) ? ILF_DISP_BLOCKED : ILF_DISP_ABSENT;
        g_ilf.disp_avx = (g_ilf.features & ILF_FEAT_AVX) ? ILF_DISP_BLOCKED : ILF_DISP_ABSENT;
        *out_selftest = 0;
        return;
    }
#else
    g_sync.os_saves_xmm = -1;
#endif

    memset((void *)g_sync.cpu_ok, 0, sizeof(g_sync.cpu_ok));
    done_cpus = winsimd_run_all_cpus(num_cpus, WINSIMD_DPC_APPLY);
    g_ilf.nproc_applied = done_cpus;
    g_cg.cpus = num_cpus;

    if (done_cpus != num_cpus) {
        winsimd_abort_and_rollback(num_cpus, CG_MULTIPROC);
        *out_selftest = (int)ILF_ST_FAIL;
        return;
    }

    st = ilf_selftest(&g_ilf);
    *out_selftest = st;
    if (st & (int)ILF_ST_FAIL) {
        winsimd_abort_and_rollback(num_cpus, CG_BAD_IDT);
        return;
    }

    if (!cg_plan(&g_ilf, &per_slot)) {
        if (g_apic_mmio) {
            MmUnmapIoSpace(g_apic_mmio, 4096u);
            g_apic_mmio = NULL;
            cg_apic = NULL;
        }
        g_cg.reason = CG_NOT_NEEDED;
        return;
    }

    if (!guard_enabled) {
        winsimd_abort_and_rollback(num_cpus, CG_DISABLED);
        return;
    }

    if (num_cpus > 1u && !cg_x2apic && !cg_apic) {
        winsimd_abort_and_rollback(num_cpus, CG_MULTIPROC);
        return;
    }

    if ((ILF_UPTR)KeGetCurrentThread() != (ILF_UPTR)cg_current_thread()) {
        winsimd_abort_and_rollback(num_cpus, CG_BAD_THREAD);
        return;
    }

    for (i = 0u; i < num_cpus; i++) {
        ILF_U32 gt = g_sync.nm_type[i] & 0x9Fu;
        if (!g_sync.cpu_ok[i] || (gt != 0x8Eu && gt != 0x8Fu) || !g_sync.nm_handler[i]) {
            winsimd_abort_and_rollback(num_cpus, CG_BAD_IDT);
            return;
        }
        if (i == 0u) {
            nm_handler = g_sync.nm_handler[0];
        } else if (g_sync.nm_handler[i] != nm_handler) {
            winsimd_abort_and_rollback(num_cpus, CG_BAD_IDT);
            return;
        }
    }

    want_slots = (per_slot <= 200u) ? 1024u : 384u;
    alloc_bytes = want_slots * per_slot + 2u * per_slot + 128u;
    if (alloc_bytes > 524288u) {
        alloc_bytes = 524288u;
    }
    g_slot_mem = ExAllocatePool(NonPagedPool, alloc_bytes);
    if (!g_slot_mem || !cg_setup(g_slot_mem, alloc_bytes)) {
        winsimd_abort_and_rollback(num_cpus, CG_NO_MEMORY);
        return;
    }

    cg_orig_nm = (ILF_UPTR)nm_handler;
    cg_set_cpus(num_cpus);
    (void)PsSetCreateThreadNotifyRoutine(winsimd_on_thread);

    if (winsimd_run_all_cpus(num_cpus, WINSIMD_DPC_HOOK) != num_cpus) {
        /* IDT may be partially hooked on some CPUs: leave memory resident
           and mark disarmed so any entered hook chains directly to cg_orig_nm. */
        cg_armed = 0u;
        g_cg.reason = CG_MULTIPROC;
        return;
    }

    cg_mark_armed(num_cpus);
    g_cg.reason = 0u;
}
#endif /* !ILF_X64 */

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    UNICODE_STRING dev_name, sym_name;
    PDEVICE_OBJECT dev_obj = NULL;
    ILF_U32 avx_policy, guard_enabled;
    int selftest_mask = 0;

    UNREFERENCED_PARAMETER(RegistryPath);

    cg_reset_state();
    ilf_detect(&g_ilf);

    avx_policy = winsimd_read_reg_dword(L"AvxPolicy", 0u);
    guard_enabled = winsimd_read_reg_dword(L"ContextGuard", 1u);

#if ILF_X64
    /* Windows XP x64: XMM0-15 + MXCSR are natively saved by SwapContext on all
       CPUs, and PatchGuard forbids kernel code patching. Keep OSXSAVE=0 so AVX
       is safely gated and SSE..SSE4.2 runs natively across all cores. */
    (void)avx_policy;
    (void)guard_enabled;
    {
        KAFFINITY active = KeQueryActiveProcessors();
        ILF_U32 n = 0u;
        while (active) {
            n += (ILF_U32)(active & 1u);
            active >>= 1;
        }
        if (n < 1u) {
            n = 1u;
        }
        (void)ilf_apply_policy_ex(&g_ilf, 1, 1);
        g_ilf.nproc_applied = n;
        selftest_mask = ilf_selftest(&g_ilf);
        g_cg.size = (ILF_U32)sizeof(g_cg);
        g_cg.magic = CG_MAGIC;
        g_cg.version = CG_VERSION;
        g_cg.cpus = n;
        g_cg.reason = (g_ilf.features & ILF_FEAT_AVX) ? CG_PATCHGUARD : CG_NOT_NEEDED;
    }
#else
    winsimd_init_x86(avx_policy, guard_enabled, &selftest_mask);
#endif

    winsimd_publish_status(selftest_mask);

    RtlInitUnicodeString(&dev_name, L"\\Device\\WINSIMD");
    if (NT_SUCCESS(IoCreateDevice(DriverObject, 0u, &dev_name, FILE_DEVICE_UNKNOWN,
                                  0u, FALSE, &dev_obj))) {
        RtlInitUnicodeString(&sym_name, L"\\DosDevices\\WINSIMD");
        (void)IoCreateSymbolicLink(&sym_name, &dev_name);
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE] = winsimd_create_close;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = winsimd_create_close;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = winsimd_ioctl;
    DriverObject->DriverUnload = NULL;

    return STATUS_SUCCESS;
}
