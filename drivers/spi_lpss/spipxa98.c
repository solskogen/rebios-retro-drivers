/*
 * spipxa98.c - Windows 98 / 98SE / Win2k / XP / XP x64 WDM Driver for Intel Gemini Lake LPSS SPI (0-2)
 * Hardware: PCI\VEN_8086&DEV_31C2, 31C4, 31C6 (Intel LPSS PXA2xx SSP SPI Host Controller)
 * Reference: Linux drivers/mfd/intel-lpss.c & drivers/spi/spi-pxa2xx.c
 */

#include "../../common/win98_wdm.h"

/* Intel LPSS Private Register Block (BAR0 + 0x200) */
#define LPSS_PRIV_CLOCKS            0x200u
#define LPSS_PRIV_RESETS            0x204u
#define LPSS_PRIV_RESETS_FUNC       ((1u << 0) | (1u << 1))
#define LPSS_PRIV_RESETS_IDMA       (1u << 2)
#define LPSS_PRIV_CS_CTRL           0x224u
#define LPSS_PRIV_CAPS              0x2FCu

#define LPSS_CS_SW_MODE             (1u << 0)
#define LPSS_CS_SW_HIGH             (1u << 1)

/* PXA2xx / Intel LPSS SSP SPI registers (BAR0 + 0x000) */
#define SSP_SSCR0                   0x00u
#define SSP_SSCR1                   0x04u
#define SSP_SSSR                    0x08u
#define SSP_SSDR                    0x10u

#define SSCR0_DSS_8BIT              0x07u
#define SSCR0_FRF_SPI               (0u << 4)
#define SSCR0_SSE                   (1u << 7)
#define SSCR0_SCR_SHIFT             8u

#define SSCR1_SPO                   (1u << 3)
#define SSCR1_SPH                   (1u << 4)

#define SSSR_TNF                    (1u << 2)
#define SSSR_RNE                    (1u << 3)
#define SSSR_BSY                    (1u << 4)

#define IOCTL_X2LSPI_INFO           CTL_CODE(FILE_DEVICE_UNKNOWN, 0x820, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_X2LSPI_XFER           CTL_CODE(FILE_DEVICE_UNKNOWN, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _X2LSPI_INFO {
    ULONG Instance;
    ULONG Sscr0;
    ULONG Sscr1;
    ULONG Sssr;
    ULONG LpssCaps;
} X2LSPI_INFO, *PX2LSPI_INFO;

typedef struct _X2LSPI_XFER_REQ {
    ULONG Length;       /* 1..64 bytes */
    ULONG Mode;         /* bit 0 = CPHA, bit 1 = CPOL */
    ULONG Divider;      /* SCR divider (0..4095) */
    UCHAR TxData[64];
    UCHAR RxData[64];
} X2LSPI_XFER_REQ, *PX2LSPI_XFER_REQ;

typedef struct _SPIPXA_DEV_EXT {
    PDEVICE_OBJECT Self;
    PDEVICE_OBJECT Pdo;
    PDEVICE_OBJECT LowerDevice;
    PVOID          MmioBase;
    ULONG          MmioLength;
    ULONG          Instance;
    ULONG          LpssCaps;
    KMUTEX         Lock;
    WCHAR          SymLinkBuf[32];
    UNICODE_STRING SymLink;
    BOOLEAN        AllowTransfers;
    BOOLEAN        Started;
    BOOLEAN        Removed;
    BOOLEAN        RemoveRefReleased;
    LONG           IoCount;
    KEVENT         RemoveEvent;
} SPIPXA_DEV_EXT, *PSPIPXA_DEV_EXT;

static volatile LONG g_SpiInstance = 0;

static VOID SpiFormatIndexedName(WCHAR *dst, const WCHAR *prefix, ULONG idx) {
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

static BOOLEAN SpiAcquireIo(PSPIPXA_DEV_EXT ext) {
    InterlockedIncrement(&ext->IoCount);
    if (ext->Removed) {
        if (InterlockedDecrement(&ext->IoCount) == 0) {
            KeSetEvent(&ext->RemoveEvent, IO_NO_INCREMENT, FALSE);
        }
        return FALSE;
    }
    return TRUE;
}

static VOID SpiReleaseIo(PSPIPXA_DEV_EXT ext) {
    if (InterlockedDecrement(&ext->IoCount) == 0) {
        KeSetEvent(&ext->RemoveEvent, IO_NO_INCREMENT, FALSE);
    }
}

static VOID SpiSetCs(PSPIPXA_DEV_EXT ext, BOOLEAN assertLow) {
    ULONG cs = w98_read32(ext->MmioBase, LPSS_PRIV_CS_CTRL);
    if (cs == 0xFFFFFFFFu) return;
    cs |= LPSS_CS_SW_MODE;
    if (assertLow) {
        cs &= ~LPSS_CS_SW_HIGH;
    } else {
        cs |= LPSS_CS_SW_HIGH;
    }
    w98_write32(ext->MmioBase, LPSS_PRIV_CS_CTRL, cs);
}

static NTSTATUS SpiHwInit(PSPIPXA_DEV_EXT ext) {
    ULONG clk;
    if (!ext->MmioBase || ext->MmioLength < 0x300u) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    w98_write32(ext->MmioBase, LPSS_PRIV_RESETS, LPSS_PRIV_RESETS_FUNC | LPSS_PRIV_RESETS_IDMA);
    w98_udelay(20u);

    clk = w98_read32(ext->MmioBase, LPSS_PRIV_CLOCKS);
    if (clk != 0xFFFFFFFFu && (clk & 1u) == 0u) {
        w98_write32(ext->MmioBase, LPSS_PRIV_CLOCKS, clk | 1u | (1u << 31));
        w98_udelay(10u);
    }

    ext->LpssCaps = w98_read32(ext->MmioBase, LPSS_PRIV_CAPS);
    w98_write32(ext->MmioBase, SSP_SSCR0, 0u);
    w98_write32(ext->MmioBase, SSP_SSCR1, 0u);
    SpiSetCs(ext, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS SpiDoXfer(PSPIPXA_DEV_EXT ext, PX2LSPI_XFER_REQ req) {
    ULONG i, div, sscr0, sscr1, tmo;

    if (req->Length == 0u || req->Length > 64u) {
        return STATUS_INVALID_PARAMETER;
    }

    div = req->Divider;
    if (div == 0u) div = 100u;
    if (div > 0xFFFu) div = 0xFFFu;

    sscr1 = 0u;
    if (req->Mode & 1u) sscr1 |= SSCR1_SPH;
    if (req->Mode & 2u) sscr1 |= SSCR1_SPO;
    sscr0 = SSCR0_DSS_8BIT | SSCR0_FRF_SPI | (div << SSCR0_SCR_SHIFT);

    w98_write32(ext->MmioBase, SSP_SSCR0, 0u);
    w98_write32(ext->MmioBase, SSP_SSCR1, sscr1);
    w98_write32(ext->MmioBase, SSP_SSCR0, sscr0 | SSCR0_SSE);

    /* Drain stale RX FIFO */
    tmo = 64u;
    while ((w98_read32(ext->MmioBase, SSP_SSSR) & SSSR_RNE) && tmo-- > 0u) {
        (VOID)w98_read32(ext->MmioBase, SSP_SSDR);
    }

    SpiSetCs(ext, TRUE);
    for (i = 0u; i < req->Length; i++) {
        tmo = 5000u;
        while ((w98_read32(ext->MmioBase, SSP_SSSR) & SSSR_TNF) == 0u) {
            if (tmo-- == 0u) {
                SpiSetCs(ext, FALSE);
                w98_write32(ext->MmioBase, SSP_SSCR0, 0u);
                return STATUS_IO_TIMEOUT;
            }
            w98_udelay(5u);
        }
        w98_write32(ext->MmioBase, SSP_SSDR, (ULONG)req->TxData[i]);

        tmo = 5000u;
        while ((w98_read32(ext->MmioBase, SSP_SSSR) & SSSR_RNE) == 0u) {
            if (tmo-- == 0u) {
                SpiSetCs(ext, FALSE);
                w98_write32(ext->MmioBase, SSP_SSCR0, 0u);
                return STATUS_IO_TIMEOUT;
            }
            w98_udelay(5u);
        }
        req->RxData[i] = (UCHAR)(w98_read32(ext->MmioBase, SSP_SSDR) & 0xFFu);
    }

    tmo = 5000u;
    while ((w98_read32(ext->MmioBase, SSP_SSSR) & SSSR_BSY) && tmo-- > 0u) {
        w98_udelay(5u);
    }
    SpiSetCs(ext, FALSE);
    w98_write32(ext->MmioBase, SSP_SSCR0, 0u);
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI SpiCreateClose(PDEVICE_OBJECT DevObj, PIRP Irp) {
    UNREFERENCED_PARAMETER(DevObj);
    return W98CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS NTAPI SpiDeviceControl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PSPIPXA_DEV_EXT ext = (PSPIPXA_DEV_EXT)DevObj->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (!SpiAcquireIo(ext)) {
        return W98CompleteIrp(Irp, STATUS_DELETE_PENDING, 0);
    }
    KeWaitForSingleObject(&ext->Lock, Executive, KernelMode, FALSE, NULL);
    if (!ext->Started || ext->Removed || !ext->MmioBase) {
        KeReleaseMutex(&ext->Lock, FALSE);
        SpiReleaseIo(ext);
        return W98CompleteIrp(Irp, STATUS_DEVICE_NOT_READY, 0);
    }

    if (code == IOCTL_X2LSPI_INFO) {
        if (outLen >= sizeof(X2LSPI_INFO) && Irp->AssociatedIrp.SystemBuffer) {
            PX2LSPI_INFO out = (PX2LSPI_INFO)Irp->AssociatedIrp.SystemBuffer;
            out->Instance = ext->Instance;
            out->Sscr0    = w98_read32(ext->MmioBase, SSP_SSCR0);
            out->Sscr1    = w98_read32(ext->MmioBase, SSP_SSCR1);
            out->Sssr     = w98_read32(ext->MmioBase, SSP_SSSR);
            out->LpssCaps = ext->LpssCaps;
            status = STATUS_SUCCESS;
            info = sizeof(X2LSPI_INFO);
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    } else if (code == IOCTL_X2LSPI_XFER) {
        if (!ext->AllowTransfers) {
            status = STATUS_ACCESS_DENIED;
        } else if (inLen >= sizeof(X2LSPI_XFER_REQ) && outLen >= sizeof(X2LSPI_XFER_REQ) &&
                   Irp->AssociatedIrp.SystemBuffer) {
            status = SpiDoXfer(ext, (PX2LSPI_XFER_REQ)Irp->AssociatedIrp.SystemBuffer);
            if (NT_SUCCESS(status)) info = sizeof(X2LSPI_XFER_REQ);
        } else {
            status = STATUS_BUFFER_TOO_SMALL;
        }
    }

    KeReleaseMutex(&ext->Lock, FALSE);
    SpiReleaseIo(ext);
    return W98CompleteIrp(Irp, status, info);
}

static VOID SpiUnmap(PSPIPXA_DEV_EXT ext) {
    KeWaitForSingleObject(&ext->Lock, Executive, KernelMode, FALSE, NULL);
    ext->Started = FALSE;
    if (ext->MmioBase) {
        MmUnmapIoSpace(ext->MmioBase, ext->MmioLength);
        ext->MmioBase = NULL;
        ext->MmioLength = 0u;
    }
    KeReleaseMutex(&ext->Lock, FALSE);
}

static NTSTATUS NTAPI SpiPnp(PDEVICE_OBJECT DevObj, PIRP Irp) {
    PSPIPXA_DEV_EXT ext = (PSPIPXA_DEV_EXT)DevObj->DeviceExtension;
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
            ext->AllowTransfers = W98ReadDriverFlag(ext->Pdo, L"AllowWrites");
            if (ext->MmioBase) {
                NTSTATUS hwSt = SpiHwInit(ext);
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
        SpiUnmap(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return W98PassDownIrp(ext->LowerDevice, Irp);

    case 0x17: /* IRP_MN_SURPRISE_REMOVAL */
        ext->Removed = TRUE;
        SpiUnmap(ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        return W98PassDownIrp(ext->LowerDevice, Irp);

    case IRP_MN_REMOVE_DEVICE:
        ext->Removed = TRUE;
        SpiUnmap(ext);
        if (!ext->RemoveRefReleased) {
            ext->RemoveRefReleased = TRUE;
            SpiReleaseIo(ext);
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

static NTSTATUS NTAPI SpiPower(PDEVICE_OBJECT DevObj, PIRP Irp) {
    return W98DefaultPower(((PSPIPXA_DEV_EXT)DevObj->DeviceExtension)->LowerDevice, Irp);
}

static NTSTATUS NTAPI SpiSystemControl(PDEVICE_OBJECT DevObj, PIRP Irp) {
    return W98PassDownIrp(((PSPIPXA_DEV_EXT)DevObj->DeviceExtension)->LowerDevice, Irp);
}

static NTSTATUS NTAPI SpiAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT Pdo) {
    WCHAR devBuf[32];
    UNICODE_STRING devName;
    PDEVICE_OBJECT fdo = NULL;
    PSPIPXA_DEV_EXT ext;
    NTSTATUS status;
    ULONG idx = (ULONG)(InterlockedIncrement((PLONG)&g_SpiInstance) - 1);

    SpiFormatIndexedName(devBuf, L"\\Device\\LPSSSPI", idx);
    RtlInitUnicodeString(&devName, devBuf);
    status = IoCreateDevice(DriverObject, sizeof(SPIPXA_DEV_EXT), &devName,
                            FILE_DEVICE_UNKNOWN, 0, FALSE, &fdo);
    if (!NT_SUCCESS(status)) return status;

    ext = (PSPIPXA_DEV_EXT)fdo->DeviceExtension;
    RtlZeroMemory(ext, sizeof(SPIPXA_DEV_EXT));
    ext->Self = fdo;
    ext->Pdo = Pdo;
    ext->Instance = idx;
    SpiFormatIndexedName(ext->SymLinkBuf, L"\\DosDevices\\LPSSSPI", idx);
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

static VOID NTAPI SpiUnload(PDRIVER_OBJECT DriverObject) {
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNREFERENCED_PARAMETER(RegistryPath);
    DriverObject->DriverExtension->AddDevice = SpiAddDevice;
    DriverObject->DriverUnload = SpiUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE] = SpiCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = SpiCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = SpiDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = SpiPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER] = SpiPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = SpiSystemControl;
    return STATUS_SUCCESS;
}
