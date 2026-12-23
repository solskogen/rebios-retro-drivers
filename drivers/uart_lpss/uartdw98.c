/*
 * uartdw98.c - Windows 98 / 98SE / Win2k / XP / XP x64 WDM Driver for Intel Gemini Lake LPSS UART (0-3)
 * Hardware: PCI\VEN_8086&DEV_31BC, 31BE, 31C0, 31EE (Synopsys DesignWare 8250 MMIO32 UART behind Intel LPSS)
 * Reference: Linux drivers/mfd/intel-lpss.c & drivers/tty/serial/8250/8250_lpss.c
 */

#include "../../common/win98_wdm.h"

/* Intel LPSS Private Register Block (BAR0 + 0x200) */
#define LPSS_PRIV_CLOCKS            0x200u
#define LPSS_PRIV_RESETS            0x204u
#define LPSS_PRIV_RESETS_FUNC       ((1u << 0) | (1u << 1))
#define LPSS_PRIV_RESETS_IDMA       (1u << 2)
#define LPSS_PRIV_CAPS              0x2FCu

/* 32-bit stride Synopsys DesignWare 8250 registers (BAR0 + 0x000) */
#define DW_UART_RBR                 0x00u
#define DW_UART_THR                 0x00u
#define DW_UART_DLL                 0x00u
#define DW_UART_IER                 0x04u
#define DW_UART_DLH                 0x04u
#define DW_UART_IIR                 0x08u
#define DW_UART_FCR                 0x08u
#define DW_UART_LCR                 0x0Cu
#define DW_UART_MCR                 0x10u
#define DW_UART_LSR                 0x14u
#define DW_UART_MSR                 0x18u
#define DW_UART_SCR                 0x1Cu
#define DW_UART_USR                 0x7Cu

#define UART_LCR_8N1                0x03u
#define UART_LCR_DLAB               0x80u
#define UART_FCR_ENABLE_FIFO        0x01u
#define UART_FCR_CLEAR_RX           0x02u
#define UART_FCR_CLEAR_TX           0x04u
#define UART_MCR_DTR                0x01u
#define UART_MCR_RTS                0x02u
#define UART_LSR_DR                 0x01u
#define UART_LSR_THRE               0x20u
#define UART_LSR_TEMT               0x40u

/* GLK LPSS UART default reference clock = 1843200 Hz (base_baud = 115200) */
#define GLK_UART_BASE_BAUD          115200u

#define IOCTL_X2LUART_INFO          CTL_CODE(FILE_DEVICE_UNKNOWN, 0x860, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_X2LUART_SET_BAUD      CTL_CODE(FILE_DEVICE_UNKNOWN, 0x861, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _X2LUART_INFO {
    ULONG Instance;
    ULONG BaudRate;
    ULONG Lsr;
    ULONG Usr;
    ULONG LpssCaps;
} X2LUART_INFO, *PX2LUART_INFO;

typedef struct _UARTDW_DEV_EXT {
    PDEVICE_OBJECT Self;
    PDEVICE_OBJECT Pdo;
    PDEVICE_OBJECT LowerDevice;
    PVOID          MmioBase;
    ULONG          MmioLength;
    ULONG          Instance;
    ULONG          BaudRate;
    ULONG          LpssCaps;
    KMUTEX         Lock;
    WCHAR          SymLinkBuf[32];
    UNICODE_STRING SymLink;
    BOOLEAN        Started;
    BOOLEAN        Removed;
    BOOLEAN        RemoveRefReleased;
    LONG           IoCount;
    KEVENT         RemoveEvent;
} UARTDW_DEV_EXT, *PUARTDW_DEV_EXT;

static volatile LONG g_UartInstance = 0;

static VOID UartFormatIndexedName(WCHAR *dst, const WCHAR *prefix, ULONG idx) {
    ULONG n = 0;
    while (prefix[n] != 0) {
        dst[n] = prefix[n];
        n++;
    }
    if (idx >= 10u) {
        dst[n++] = (WCHAR)(L'0' + ((idx / 10u) % 10u));
    }
    dst[n++] = (WCHAR)(L'0' + (idx % 10u));
    dst[n] = 0;
}

static BOOLEAN UartAcquireIo(PUARTDW_DEV_EXT ext) {
    InterlockedIncrement(&ext->IoCount);
    if (ext->Removed) {
        if (InterlockedDecrement(&ext->IoCount) == 0) {
            KeSetEvent(&ext->RemoveEvent, IO_NO_INCREMENT, FALSE);
        }
        return FALSE;
    }
    return TRUE;
}

static VOID UartReleaseIo(PUARTDW_DEV_EXT ext) {
    if (InterlockedDecrement(&ext->IoCount) == 0) {
        KeSetEvent(&ext->RemoveEvent, IO_NO_INCREMENT, FALSE);
    }
}

static VOID UartSetBaudLocked(PUARTDW_DEV_EXT ext, ULONG baud) {
    ULONG divisor;
    if (baud == 0u || baud > GLK_UART_BASE_BAUD) {
        baud = GLK_UART_BASE_BAUD;
    }
    divisor = GLK_UART_BASE_BAUD / baud;
    if (divisor == 0u) divisor = 1u;
    if (divisor > 0xFFFFu) divisor = 0xFFFFu;

    w98_write32(ext->MmioBase, DW_UART_IER, 0u);
    w98_write32(ext->MmioBase, DW_UART_LCR, UART_LCR_DLAB | UART_LCR_8N1);
    w98_write32(ext->MmioBase, DW_UART_DLL, divisor & 0xFFu);
    w98_write32(ext->MmioBase, DW_UART_DLH, (divisor >> 8) & 0xFFu);
    w98_write32(ext->MmioBase, DW_UART_LCR, UART_LCR_8N1);
    w98_write32(ext->MmioBase, DW_UART_FCR,
                UART_FCR_ENABLE_FIFO | UART_FCR_CLEAR_RX | UART_FCR_CLEAR_TX);
    w98_write32(ext->MmioBase, DW_UART_MCR, UART_MCR_DTR | UART_MCR_RTS);
    ext->BaudRate = GLK_UART_BASE_BAUD / divisor;
}

static NTSTATUS UartHwInit(PUARTDW_DEV_EXT ext) {
    ULONG clk;
    if (!ext->MmioBase || ext->MmioLength < 0x300u) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Release Intel LPSS host + iDMA resets */
    w98_write32(ext->MmioBase, LPSS_PRIV_RESETS, LPSS_PRIV_RESETS_FUNC | LPSS_PRIV_RESETS_IDMA);
    w98_udelay(20u);

    /* Ensure LPSS clock gate is enabled (preserve BIOS M/N if already programmed) */
    clk = w98_read32(ext->MmioBase, LPSS_PRIV_CLOCKS);
    if (clk != 0xFFFFFFFFu && (clk & 1u) == 0u) {
        w98_write32(ext->MmioBase, LPSS_PRIV_CLOCKS, clk | 1u | (1u << 31));
        w98_udelay(10u);
    }

    ext->LpssCaps = w98_read32(ext->MmioBase, LPSS_PRIV_CAPS);
    UartSetBaudLocked(ext, GLK_UART_BASE_BAUD);
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI UartCreateClose(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    return W98CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS NTAPI UartRead(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PUARTDW_DEV_EXT ext = (PUARTDW_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG maxLen = sp->Parameters.Read.Length;
    PUCHAR buf = (PUCHAR)Irp->AssociatedIrp.SystemBuffer;
    ULONG count = 0u;

    if (!UartAcquireIo(ext)) {
        return W98CompleteIrp(Irp, STATUS_DELETE_PENDING, 0);
    }
    KeWaitForSingleObject(&ext->Lock, Executive, KernelMode, FALSE, NULL);
    if (!ext->Started || ext->Removed || !ext->MmioBase) {
        KeReleaseMutex(&ext->Lock, FALSE);
        UartReleaseIo(ext);
        return W98CompleteIrp(Irp, STATUS_DEVICE_NOT_READY, 0);
    }

    while (count < maxLen && buf) {
        ULONG lsr = w98_read32(ext->MmioBase, DW_UART_LSR);
        if ((lsr & UART_LSR_DR) == 0u) break;
        buf[count++] = (UCHAR)(w98_read32(ext->MmioBase, DW_UART_RBR) & 0xFFu);
    }

    KeReleaseMutex(&ext->Lock, FALSE);
    UartReleaseIo(ext);
    return W98CompleteIrp(Irp, STATUS_SUCCESS, count);
}

static NTSTATUS NTAPI UartWrite(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PUARTDW_DEV_EXT ext = (PUARTDW_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG len = sp->Parameters.Write.Length;
    PUCHAR buf = (PUCHAR)Irp->AssociatedIrp.SystemBuffer;
    ULONG i;

    if (!UartAcquireIo(ext)) {
        return W98CompleteIrp(Irp, STATUS_DELETE_PENDING, 0);
    }
    KeWaitForSingleObject(&ext->Lock, Executive, KernelMode, FALSE, NULL);
    if (!ext->Started || ext->Removed || !ext->MmioBase) {
        KeReleaseMutex(&ext->Lock, FALSE);
        UartReleaseIo(ext);
        return W98CompleteIrp(Irp, STATUS_DEVICE_NOT_READY, 0);
    }

    for (i = 0u; i < len && buf; i++) {
        ULONG tmo = 5000u;
        while ((w98_read32(ext->MmioBase, DW_UART_LSR) & UART_LSR_THRE) == 0u) {
            if (tmo == 0u) break;
            tmo--;
            w98_udelay(10u);
        }
        if ((w98_read32(ext->MmioBase, DW_UART_LSR) & UART_LSR_THRE) == 0u) break;
        w98_write32(ext->MmioBase, DW_UART_THR, (ULONG)buf[i]);
    }

    KeReleaseMutex(&ext->Lock, FALSE);
    UartReleaseIo(ext);
    return W98CompleteIrp(Irp, STATUS_SUCCESS, i);
}

static NTSTATUS NTAPI UartDeviceControl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PUARTDW_DEV_EXT ext = (PUARTDW_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (!UartAcquireIo(ext)) {
        return W98CompleteIrp(Irp, STATUS_DELETE_PENDING, 0);
    }
    KeWaitForSingleObject(&ext->Lock, Executive, KernelMode, FALSE, NULL);
    if (!ext->Started || ext->Removed || !ext->MmioBase) {
        KeReleaseMutex(&ext->Lock, FALSE);
        UartReleaseIo(ext);
        return W98CompleteIrp(Irp, STATUS_DEVICE_NOT_READY, 0);
    }

    if (code == IOCTL_X2LUART_INFO) {
        if (outLen >= sizeof(X2LUART_INFO) && Irp->AssociatedIrp.SystemBuffer) {
            PX2LUART_INFO out = (PX2LUART_INFO)Irp->AssociatedIrp.SystemBuffer;
            out->Instance = ext->Instance;
            out->BaudRate = ext->BaudRate;
            out->Lsr      = w98_read32(ext->MmioBase, DW_UART_LSR);
            out->Usr      = w98_read32(ext->MmioBase, DW_UART_USR);
            out->LpssCaps = ext->LpssCaps;
            status = STATUS_SUCCESS;
            info = sizeof(X2LUART_INFO);
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    } else if (code == IOCTL_X2LUART_SET_BAUD) {
        if (inLen >= sizeof(ULONG) && Irp->AssociatedIrp.SystemBuffer) {
            ULONG baud = *(PULONG)Irp->AssociatedIrp.SystemBuffer;
            UartSetBaudLocked(ext, baud);
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    }

    KeReleaseMutex(&ext->Lock, FALSE);
    UartReleaseIo(ext);
    return W98CompleteIrp(Irp, status, info);
}

static VOID UartUnmap(PUARTDW_DEV_EXT ext) {
    KeWaitForSingleObject(&ext->Lock, Executive, KernelMode, FALSE, NULL);
    ext->Started = FALSE;
    if (ext->MmioBase) {
        MmUnmapIoSpace(ext->MmioBase, ext->MmioLength);
        ext->MmioBase = NULL;
        ext->MmioLength = 0u;
    }
    KeReleaseMutex(&ext->Lock, FALSE);
}

static NTSTATUS NTAPI UartPnp(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PUARTDW_DEV_EXT ext = (PUARTDW_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = W98ForwardIrpSynchronous(ext->LowerDevice, Irp);
        if (NT_SUCCESS(status)) {
            PCM_RESOURCE_LIST res = sp->Parameters.StartDevice.AllocatedResourcesTranslated;
            if (!res) res = sp->Parameters.StartDevice.AllocatedResources;
            KeWaitForSingleObject(&ext->Lock, Executive, KernelMode, FALSE, NULL);
            if (res && res->Count > 0) {
                ULONG i;
                PCM_PARTIAL_RESOURCE_LIST list = &res->List[0].PartialResourceList;
                for (i = 0u; i < list->Count; i++) {
                    PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[i];
                    if (d->Type == CmResourceTypeMemory && !ext->MmioBase) {
                        ext->MmioLength = d->u.Memory.Length;
                        ext->MmioBase = MmMapIoSpace(d->u.Memory.Start, ext->MmioLength, MmNonCached);
                        break;
                    }
                }
            }
            if (ext->MmioBase) {
                NTSTATUS hwSt = UartHwInit(ext);
                if (NT_SUCCESS(hwSt)) {
                    ext->Started = TRUE;
                } else {
                    MmUnmapIoSpace(ext->MmioBase, ext->MmioLength);
                    ext->MmioBase = NULL;
                    ext->MmioLength = 0u;
                    status = hwSt;
                }
            }
            KeReleaseMutex(&ext->Lock, FALSE);
        }
        return W98CompleteIrp(Irp, status, 0);

    case IRP_MN_STOP_DEVICE:
        UartUnmap(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return W98PassDownIrp(ext->LowerDevice, Irp);

    case 0x17: /* IRP_MN_SURPRISE_REMOVAL */
        ext->Removed = TRUE;
        UartUnmap(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return W98PassDownIrp(ext->LowerDevice, Irp);

    case IRP_MN_REMOVE_DEVICE:
        ext->Removed = TRUE;
        UartUnmap(ext);
        if (!ext->RemoveRefReleased) {
            ext->RemoveRefReleased = TRUE;
            UartReleaseIo(ext);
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

static NTSTATUS NTAPI UartPower(PDEVICE_OBJECT DevObj, PIRP Irp) {
    return W98DefaultPower(((PUARTDW_DEV_EXT)DevObj->DeviceExtension)->LowerDevice, Irp);
}

static NTSTATUS NTAPI UartSystemControl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    return W98PassDownIrp(((PUARTDW_DEV_EXT)DevObj->DeviceExtension)->LowerDevice, Irp);
}

static NTSTATUS NTAPI UartAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT Pdo) {
    WCHAR devBuf[32];
    UNICODE_STRING devName;
    PDEVICE_OBJECT fdo = NULL;
    PUARTDW_DEV_EXT ext;
    NTSTATUS status;
    ULONG idx = (ULONG)(InterlockedIncrement((PLONG)&g_UartInstance) - 1);

    UartFormatIndexedName(devBuf, L"\\Device\\LPSSUART", idx);
    RtlInitUnicodeString(&devName, devBuf);
    status = IoCreateDevice(DriverObject, sizeof(UARTDW_DEV_EXT), &devName,
                            FILE_DEVICE_SERIAL_PORT, 0, FALSE, &fdo);
    if (!NT_SUCCESS(status)) return status;

    ext = (PUARTDW_DEV_EXT)fdo->DeviceExtension;
    RtlZeroMemory(ext, sizeof(UARTDW_DEV_EXT));
    ext->Self = fdo;
    ext->Pdo = Pdo;
    ext->Instance = idx;
    UartFormatIndexedName(ext->SymLinkBuf, L"\\DosDevices\\LPSSUART", idx);
    RtlInitUnicodeString(&ext->SymLink, ext->SymLinkBuf);
    ext->IoCount = 1;
    KeInitializeEvent(&ext->RemoveEvent, NotificationEvent, FALSE);
    KeInitializeMutex(&ext->Lock, 0);

    ext->LowerDevice = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!ext->LowerDevice) {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }

    IoCreateSymbolicLink(&ext->SymLink, &devName);
    fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID NTAPI UartUnload(PDRIVER_OBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);
    DriverObject->DriverExtension->AddDevice = UartAddDevice;
    DriverObject->DriverUnload = UartUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = UartCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = UartCreateClose;
    DriverObject->MajorFunction[IRP_MJ_READ] = UartRead;
    DriverObject->MajorFunction[IRP_MJ_WRITE] = UartWrite;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = UartDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = UartPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = UartPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = UartSystemControl;
    return STATUS_SUCCESS;
}
