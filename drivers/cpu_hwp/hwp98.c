/*
 * hwp98.c - Windows 98 / 98SE / Win2k / XP / XP x64 Intel HWP / EIST Turbo Enabler
 * Hardware: PCI\VEN_8086&DEV_31F0 (Intel Gemini Lake Host Bridge, passive FDO)
 *
 * Gemini Lake does not expose an Alder Lake PCI PMT VSEC device, so this
 * lightweight passive driver binds to the Host Bridge (00:00.0) and enables
 * Intel HWP autonomous turbo (or EIST burst turbo fallback) across all active
 * CPUs, logging effective MHz / HWP / thermal telemetry to Services\hwp2k and
 * exposing \\.\INTHWP0 IOCTL_HWP_INFO.
 */

#include "../../common/win98_wdm.h"

#define IOCTL_HWP_INFO CTL_CODE(FILE_DEVICE_UNKNOWN, 0x840, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _HWP_INFO {
    ULONG HwpStatus;
    ULONG TscMHz;
    ULONG EffMHzBefore;
    ULONG EffMHzAfter;
    ULONG HwpCaps;
    ULONG HwpReqAfter;
    ULONG CpuCount;
} HWP_INFO, *PHWP_INFO;

typedef struct _HWP_DEV_EXT {
    PDEVICE_OBJECT Self;
    PDEVICE_OBJECT Pdo;
    PDEVICE_OBJECT LowerDevice;
    KMUTEX         Lock;
    HWP_INFO       Info;
    BOOLEAN        Started;
    BOOLEAN        Removed;
    BOOLEAN        RemoveRefReleased;
    LONG           IoCount;
    KEVENT         RemoveEvent;
    UNICODE_STRING SymLink;
} HWP_DEV_EXT, *PHWP_DEV_EXT;

#ifdef WIN2K
#ifndef _WIN64
__declspec(dllimport) KAFFINITY NTAPI KeQueryActiveProcessors(VOID);
__declspec(dllimport) VOID NTAPI KeSetSystemAffinityThread(KAFFINITY Affinity);
__declspec(dllimport) VOID NTAPI KeRevertToUserAffinityThread(VOID);
#define HWP_MAX_CPUS 32u
#else
#define HWP_MAX_CPUS 64u
#endif
#endif

#define MSR_IA32_MPERF             0x000000E7UL
#define MSR_IA32_APERF             0x000000E8UL
#define MSR_IA32_PERF_STATUS       0x00000198UL
#define MSR_IA32_PERF_CTL          0x00000199UL
#define MSR_IA32_CLOCK_MODULATION  0x0000019AUL
#define MSR_IA32_THERM_STATUS      0x0000019CUL
#define MSR_IA32_MISC_ENABLE       0x000001A0UL
#define MSR_IA32_ENERGY_PERF_BIAS  0x000001B0UL
#define MSR_IA32_PM_ENABLE         0x00000770UL
#define MSR_IA32_HWP_CAPABILITIES  0x00000771UL
#define MSR_IA32_HWP_REQUEST       0x00000774UL

static __inline VOID hwp_cpuid(ULONG leaf, ULONG *eax, ULONG *ebx, ULONG *ecx, ULONG *edx) {
    ULONG a, b, c, d;
    __asm__ __volatile__("cpuid"
        : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
        : "a"(leaf), "c"(0));
    if (eax) *eax = a;
    if (ebx) *ebx = b;
    if (ecx) *ecx = c;
    if (edx) *edx = d;
}

static __inline VOID hwp_rdmsr(ULONG msr, ULONG *lo, ULONG *hi) {
    ULONG l, h;
    __asm__ __volatile__("rdmsr" : "=a"(l), "=d"(h) : "c"(msr));
    if (lo) *lo = l;
    if (hi) *hi = h;
}

static __inline VOID hwp_wrmsr(ULONG msr, ULONG lo, ULONG hi) {
    __asm__ __volatile__("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

static __inline ULONGLONG hwp_rdtsc(VOID) {
    ULONG lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((ULONGLONG)hi << 32) | (ULONGLONG)lo;
}

static __inline VOID hwp_reg_dword(PCWSTR name, ULONG val) {
#ifdef WIN2K
    RtlWriteRegistryValue(RTL_REGISTRY_SERVICES, L"hwp2k", (PWSTR)name,
                          REG_DWORD, &val, sizeof(val));
#else
    UNREFERENCED_PARAMETER(name);
    UNREFERENCED_PARAMETER(val);
#endif
}

static ULONG hwp_measure_mhz(ULONG hasAperf, ULONG hasEist, ULONG *outTscMHz, ULONG *outPerfSts) {
    ULONGLONG t0, t1, tsc_per_ms, target;
    ULONGLONG a0 = 0ULL, m0 = 0ULL, a1 = 0ULL, m1 = 0ULL;
    ULONGLONG dAperf, dMperf;
    ULONG lo = 0UL, hi = 0UL, tscMHz = 0UL, iters;
    volatile ULONG acc = 0UL;

    t0 = hwp_rdtsc();
    w98_udelay(1000u);
    t1 = hwp_rdtsc();
    tsc_per_ms = (t1 >= t0) ? (t1 - t0) : 0ULL;
    if (tsc_per_ms > 0xFFFFFFFFULL) {
        tscMHz = 0xFFFFFFFFUL / 1000UL;
    } else {
        tscMHz = (ULONG)tsc_per_ms / 1000UL;
    }
    if (outTscMHz) *outTscMHz = tscMHz;
    if (outPerfSts) *outPerfSts = 0UL;

    target = tsc_per_ms * 5ULL;
    if (hasAperf) {
        hwp_rdmsr(MSR_IA32_APERF, &lo, &hi);
        a0 = ((ULONGLONG)hi << 32) | (ULONGLONG)lo;
        hwp_rdmsr(MSR_IA32_MPERF, &lo, &hi);
        m0 = ((ULONGLONG)hi << 32) | (ULONGLONG)lo;
    }

    t0 = hwp_rdtsc();
    for (iters = 0UL; iters < 200000000UL; iters++) {
        acc = acc * 1664525UL + 1013904223UL;
        if (target != 0ULL && (iters & 0x3FFUL) == 0UL) {
            t1 = hwp_rdtsc();
            if (t1 >= t0 && (t1 - t0) >= target) {
                break;
            }
        }
    }
    (void)acc;

    if (hasEist) {
        hwp_rdmsr(MSR_IA32_PERF_STATUS, &lo, &hi);
        if (outPerfSts) *outPerfSts = lo;
    }
    if (!hasAperf) return 0UL;

    hwp_rdmsr(MSR_IA32_APERF, &lo, &hi);
    a1 = ((ULONGLONG)hi << 32) | (ULONGLONG)lo;
    hwp_rdmsr(MSR_IA32_MPERF, &lo, &hi);
    m1 = ((ULONGLONG)hi << 32) | (ULONGLONG)lo;

    dAperf = (a1 >= a0) ? (a1 - a0) : 0ULL;
    dMperf = (m1 >= m0) ? (m1 - m0) : 0ULL;
    while (dAperf > 0x7FFFFULL || dMperf > 0x7FFFFULL) {
        dAperf >>= 1;
        dMperf >>= 1;
    }
    if (dMperf == 0ULL || tscMHz == 0UL) return 0UL;
    return ((ULONG)dAperf * tscMHz) / (ULONG)dMperf;
}

static VOID hwp_configure(PHWP_DEV_EXT ext) {
    ULONG eax = 0UL, ebx = 0UL, ecx = 0UL, edx = 0UL;
    ULONG maxLeaf;
    ULONG hasEist, hasAcpi, hasHwp, hasHwpEpp, hasAperf, hasEpb, hasTurbo;
    ULONG tscMHz = 0UL, tscMHz2 = 0UL;
    ULONG effBefore = 0UL, effAfter = 0UL;
    ULONG perfStsBefore = 0UL, perfStsAfter = 0UL;
    ULONG pmEnBefore = 0UL, pmEnAfter = 0UL;
    ULONG hwpCaps = 0UL, hwpReqBefore = 0UL, hwpReqAfter = 0UL;
    ULONG configuredCpus = 0UL;
    ULONG lo = 0UL, hi = 0UL;

    RtlZeroMemory(&ext->Info, sizeof(ext->Info));

    hwp_cpuid(0UL, &maxLeaf, &ebx, &ecx, &edx);
    if (maxLeaf < 6UL || ebx != 0x756e6547UL || edx != 0x49656e69UL || ecx != 0x6c65746eUL) {
        hwp_reg_dword(L"DiagHwpStatus", 0UL);
        return;
    }

    hwp_cpuid(1UL, &eax, &ebx, &ecx, &edx);
    hasEist = (ecx & (1UL << 7)) ? 1UL : 0UL;
    hasAcpi = (edx & (1UL << 22)) ? 1UL : 0UL;

    hwp_cpuid(6UL, &eax, &ebx, &ecx, &edx);
    hasTurbo  = (eax & (1UL << 1)) ? 1UL : 0UL;
    hasHwp    = (eax & (1UL << 7)) ? 1UL : 0UL;
    hasHwpEpp = (eax & (1UL << 10)) ? 1UL : 0UL;
    hasAperf  = (ecx & 1UL) ? 1UL : 0UL;
    hasEpb    = (ecx & (1UL << 3)) ? 1UL : 0UL;

#ifdef WIN2K
    KeSetSystemAffinityThread((KAFFINITY)1u);
#endif

    effBefore = hwp_measure_mhz(hasAperf, hasEist, &tscMHz, &perfStsBefore);
    ext->Info.TscMHz = tscMHz;
    ext->Info.EffMHzBefore = effBefore;
    hwp_reg_dword(L"DiagTscMHz", tscMHz);
    hwp_reg_dword(L"DiagEffMHzBefore", effBefore);
    hwp_reg_dword(L"DiagPerfStsBefore", perfStsBefore);

    if (hasEist) {
        hwp_rdmsr(MSR_IA32_PERF_CTL, &lo, &hi);
        hwp_reg_dword(L"DiagPerfCtlBefore", lo);
        hwp_rdmsr(MSR_IA32_MISC_ENABLE, &lo, &hi);
        hwp_reg_dword(L"DiagMiscEnLo", lo);
        hwp_reg_dword(L"DiagMiscEnHi", hi);
        /* Ensure EIST (bit 16) is enabled and Turbo Mode Disable (bit 38 = hi bit 6) is clear */
        if (hasTurbo && ((hi & (1UL << 6)) != 0UL || (lo & (1UL << 16)) == 0UL)) {
            hwp_wrmsr(MSR_IA32_MISC_ENABLE, lo | (1UL << 16), hi & ~(1UL << 6));
        }
    }
    if (hasAcpi) {
        hwp_rdmsr(MSR_IA32_CLOCK_MODULATION, &lo, &hi);
        hwp_reg_dword(L"DiagClkModBefore", lo);
        hwp_rdmsr(MSR_IA32_THERM_STATUS, &lo, &hi);
        hwp_reg_dword(L"DiagThermSts", lo);
    }

    if (W98ReadDriverFlag(ext->Pdo, L"DisableHwp")) {
        ext->Info.HwpStatus = 2UL;
        hwp_reg_dword(L"DiagHwpStatus", 2UL);
#ifdef WIN2K
        KeRevertToUserAffinityThread();
#endif
        return;
    }

    if (hasHwp) {
        hwp_rdmsr(MSR_IA32_PM_ENABLE, &pmEnBefore, &hi);
        hwp_reg_dword(L"DiagPmEnBefore", pmEnBefore);
        if ((pmEnBefore & 1UL) == 0UL) {
            hwp_wrmsr(MSR_IA32_PM_ENABLE, 1UL, 0UL);
        }
        hwp_rdmsr(MSR_IA32_PM_ENABLE, &pmEnAfter, &hi);
        hwp_reg_dword(L"DiagPmEnAfter", pmEnAfter);
        if ((pmEnAfter & 1UL) != 0UL) {
#ifdef WIN2K
            KAFFINITY active = KeQueryActiveProcessors();
            ULONG cpu;
            for (cpu = 0UL; cpu < HWP_MAX_CPUS; cpu++) {
                ULONG highest, efficient, lowest, minPerf, reqLo;
                if (!(active & ((KAFFINITY)1ULL << cpu))) continue;
                KeSetSystemAffinityThread((KAFFINITY)1ULL << cpu);
                hwp_rdmsr(MSR_IA32_HWP_CAPABILITIES, &lo, &hi);
                highest   = lo & 0xFFUL;
                efficient = (lo >> 16) & 0xFFUL;
                lowest    = (lo >> 24) & 0xFFUL;
                if (cpu == 0UL) {
                    hwpCaps = lo;
                    hwp_rdmsr(MSR_IA32_HWP_REQUEST, &hwpReqBefore, &hi);
                }
                if (highest == 0UL) continue;
                minPerf = (lowest != 0UL && lowest <= highest) ? lowest
                        : ((efficient != 0UL && efficient <= highest) ? efficient : 1UL);
                reqLo = (minPerf & 0xFFUL) | ((highest & 0xFFUL) << 8);
                if (hasHwpEpp) reqLo |= (0x20UL << 24);
                hwp_wrmsr(MSR_IA32_HWP_REQUEST, reqLo, 0UL);
                if (hasEpb) hwp_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 4UL, 0UL);
                if (cpu == 0UL) hwpReqAfter = reqLo;
                configuredCpus++;
            }
            KeSetSystemAffinityThread((KAFFINITY)1u);
#else
            ULONG highest, efficient, lowest, minPerf, reqLo;
            hwp_rdmsr(MSR_IA32_HWP_CAPABILITIES, &lo, &hi);
            hwpCaps   = lo;
            highest   = lo & 0xFFUL;
            efficient = (lo >> 16) & 0xFFUL;
            lowest    = (lo >> 24) & 0xFFUL;
            hwp_rdmsr(MSR_IA32_HWP_REQUEST, &hwpReqBefore, &hi);
            if (highest != 0UL) {
                minPerf = (lowest != 0UL && lowest <= highest) ? lowest
                        : ((efficient != 0UL && efficient <= highest) ? efficient : 1UL);
                reqLo = (minPerf & 0xFFUL) | ((highest & 0xFFUL) << 8);
                if (hasHwpEpp) reqLo |= (0x20UL << 24);
                hwp_wrmsr(MSR_IA32_HWP_REQUEST, reqLo, 0UL);
                if (hasEpb) hwp_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 4UL, 0UL);
                hwpReqAfter = reqLo;
                configuredCpus = 1UL;
            }
#endif
        }
    } else if (hasEpb) {
        hwp_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 4UL, 0UL);
        configuredCpus = 1UL;
    }

    w98_mdelay(2u);
    effAfter = hwp_measure_mhz(hasAperf, hasEist, &tscMHz2, &perfStsAfter);

    ext->Info.EffMHzAfter = effAfter;
    ext->Info.HwpCaps     = hwpCaps;
    ext->Info.HwpReqAfter = hwpReqAfter;
    ext->Info.CpuCount    = configuredCpus;
    ext->Info.HwpStatus   = hasHwp ? ((pmEnBefore & 1UL) ? 3UL : 1UL) : (hasEist ? 4UL : 0UL);

    hwp_reg_dword(L"DiagEffMHzAfter", effAfter);
    hwp_reg_dword(L"DiagPerfStsAfter", perfStsAfter);
    hwp_reg_dword(L"DiagHwpCaps", hwpCaps);
    hwp_reg_dword(L"DiagHwpReqBefore", hwpReqBefore);
    hwp_reg_dword(L"DiagHwpReqAfter", hwpReqAfter);
    hwp_reg_dword(L"DiagCpuCount", configuredCpus);
    hwp_reg_dword(L"DiagHwpStatus", ext->Info.HwpStatus);

#ifdef WIN2K
    KeRevertToUserAffinityThread();
#endif
}

static BOOLEAN HwpAcquireIo(PHWP_DEV_EXT ext) {
    InterlockedIncrement(&ext->IoCount);
    if (ext->Removed) {
        if (InterlockedDecrement(&ext->IoCount) == 0) {
            KeSetEvent(&ext->RemoveEvent, IO_NO_INCREMENT, FALSE);
        }
        return FALSE;
    }
    return TRUE;
}

static VOID HwpReleaseIo(PHWP_DEV_EXT ext) {
    if (InterlockedDecrement(&ext->IoCount) == 0) {
        KeSetEvent(&ext->RemoveEvent, IO_NO_INCREMENT, FALSE);
    }
}

static NTSTATUS NTAPI HwpCreateClose(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    return W98CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS NTAPI HwpDeviceControl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PHWP_DEV_EXT ext = (PHWP_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (!HwpAcquireIo(ext)) {
        return W98CompleteIrp(Irp, STATUS_DELETE_PENDING, 0);
    }
    KeWaitForSingleObject(&ext->Lock, Executive, KernelMode, FALSE, NULL);
    if (ext->Started && !ext->Removed && code == IOCTL_HWP_INFO) {
        if (outLen >= sizeof(HWP_INFO) && Irp->AssociatedIrp.SystemBuffer) {
            RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &ext->Info, sizeof(HWP_INFO));
            status = STATUS_SUCCESS;
            info = sizeof(HWP_INFO);
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    }
    KeReleaseMutex(&ext->Lock, FALSE);
    HwpReleaseIo(ext);
    return W98CompleteIrp(Irp, status, info);
}

static NTSTATUS NTAPI HwpPnp(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PHWP_DEV_EXT ext = (PHWP_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = W98ForwardIrpSynchronous(ext->LowerDevice, Irp);
        if (NT_SUCCESS(status)) {
            hwp_configure(ext);
            ext->Started = TRUE;
        }
        return W98CompleteIrp(Irp, status, 0);

    case IRP_MN_STOP_DEVICE:
        ext->Started = FALSE;
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return W98PassDownIrp(ext->LowerDevice, Irp);

    case 0x17: /* IRP_MN_SURPRISE_REMOVAL */
        ext->Removed = TRUE;
        ext->Started = FALSE;
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return W98PassDownIrp(ext->LowerDevice, Irp);

    case IRP_MN_REMOVE_DEVICE:
        ext->Removed = TRUE;
        ext->Started = FALSE;
        if (!ext->RemoveRefReleased) {
            ext->RemoveRefReleased = TRUE;
            HwpReleaseIo(ext);
        }
        KeWaitForSingleObject(&ext->RemoveEvent, Executive, KernelMode, FALSE, NULL);
        IoDeleteSymbolicLink(&ext->SymLink);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        status = W98PassDownIrp(ext->LowerDevice, Irp);
        IoDetachDevice(ext->LowerDevice);
        IoDeleteDevice(DevObj);
        return status;

    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return W98PassDownIrp(ext->LowerDevice, Irp);

    default:
        return W98PassDownIrp(ext->LowerDevice, Irp);
    }
}

static NTSTATUS NTAPI HwpPower(PDEVICE_OBJECT DevObj, PIRP Irp) {
    return W98DefaultPower(((PHWP_DEV_EXT)DevObj->DeviceExtension)->LowerDevice, Irp);
}

static NTSTATUS NTAPI HwpSystemControl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    return W98PassDownIrp(((PHWP_DEV_EXT)DevObj->DeviceExtension)->LowerDevice, Irp);
}

static NTSTATUS NTAPI HwpAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT Pdo) {
    UNICODE_STRING devName, symLink;
    PDEVICE_OBJECT fdo = NULL;
    PHWP_DEV_EXT ext;
    NTSTATUS status;

    RtlInitUnicodeString(&devName, L"\\Device\\INTHWP0");
    RtlInitUnicodeString(&symLink, L"\\DosDevices\\INTHWP0");
    status = IoCreateDevice(DriverObject, sizeof(HWP_DEV_EXT), &devName,
                            FILE_DEVICE_UNKNOWN, 0, FALSE, &fdo);
    if (!NT_SUCCESS(status)) return status;

    ext = (PHWP_DEV_EXT)fdo->DeviceExtension;
    RtlZeroMemory(ext, sizeof(HWP_DEV_EXT));
    ext->Self = fdo;
    ext->Pdo = Pdo;
    ext->SymLink = symLink;
    ext->IoCount = 1;
    KeInitializeEvent(&ext->RemoveEvent, NotificationEvent, FALSE);
    KeInitializeMutex(&ext->Lock, 0);

    ext->LowerDevice = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!ext->LowerDevice) {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }

    IoCreateSymbolicLink(&symLink, &devName);
    fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID NTAPI HwpUnload(PDRIVER_OBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);
    DriverObject->DriverExtension->AddDevice = HwpAddDevice;
    DriverObject->DriverUnload = HwpUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = HwpCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = HwpCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = HwpDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = HwpPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = HwpPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = HwpSystemControl;
    return STATUS_SUCCESS;
}
