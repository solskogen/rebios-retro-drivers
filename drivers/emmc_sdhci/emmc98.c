/*
 * emmc98.c - Windows 98 / 98SE / Win2k / XP IOS SCSI Miniport Driver for Intel Gemini Lake eMMC & SD
 * Hardware: PCI\VEN_8086&DEV_31CC (GLK eMMC), PCI\VEN_8086&DEV_31CA (GLK SD Card)
 *
 * Deployed as \WINDOWS\SYSTEM\IOSUBSYS\emmc98.mpd, loaded by SCSIPORT.PDR via *IOS.
 * Imports ONLY scsiport.sys.
 *
 * Built on common/hwcore/sdhci_core.c (ported from Linux v6.12 sdhci.c /
 * sdhci-pci-core.c / mmc.c, GPL-2.0):
 *   - 8-bit High-Speed (50/52 MHz) eMMC initialization
 *   - Scatter/gather ADMA2 DMA via ScsiPortGetUncachedExtension +
 *     ScsiPortGetPhysicalAddress with interrupt-driven completion in HwInterrupt
 *   - Automatic PIO fallback for unaligned buffers or if DMA resources fail
 */
#if !defined(_AMD64_) && !defined(_X86_)
#define _X86_ 1
#endif

#include <ntdef.h>
#include <miniport.h>
#include <srb.h>
#include <scsi.h>

#include "sdhci_core.h"

#define EMMC_MAX_TRANSFER_LEN       65536u  /* 128 sectors per SRB */
#define EMMC_MAX_PHYS_BREAKS        64u     /* <= 65 SG segments -> fits easily in 128 ADMA2 descs */
#define EMMC_ADMA_DESCS             SDHCI_ADMA2_MAX_DESCS
#define EMMC_ADMA_ALIGN             64u
#define EMMC_ADMA_UNCACHED_BYTES    (EMMC_ADMA_DESCS * sizeof(sdhci_adma2_desc_t) + EMMC_ADMA_ALIGN)

/* SCSI Sense Keys / ASCs */
#define SENSE_NO_SENSE              0x00u
#define SENSE_NOT_READY             0x02u
#define SENSE_MEDIUM_ERROR          0x03u
#define SENSE_HARDWARE_ERROR        0x04u
#define SENSE_ILLEGAL_REQUEST       0x05u

#define ASC_NO_ASC                  0x00u
#define ASC_LBA_OUT_OF_RANGE        0x21u
#define ASC_INVALID_COMMAND         0x20u
#define ASC_INVALID_CDB_FIELD       0x24u
#define ASC_LUN_NOT_READY           0x04u

typedef struct _EMMC_DEV_EXT {
    PUCHAR              MmioBase;
    sdhci_host_t        Host;

    PSCSI_REQUEST_BLOCK ActiveSrb;
    ULONG               ActiveLba;
    USHORT              ActiveBlocks;
    BOOLEAN             ActiveIsWrite;

    UCHAR               LastSenseKey;
    UCHAR               LastAsc;
    UCHAR               LastAscq;

    ULONG               WdTicks;        /* polls since the in-flight ADMA I/O started */
    USHORT              PioDoneBlocks;  /* blocks completed in chunked PIO fallback */
    BOOLEAN             PioMode;        /* timer-driven chunked PIO fallback active */
    BOOLEAN             ErrPending;     /* EmmcErrorTimer is scheduled; watchdog must not replace it */

    sdhci_sg_entry_t    SgBuf[EMMC_ADMA_DESCS];
#ifndef WIN2K
    UCHAR               MapPhysThunk[32];
    UCHAR               PioBounce[SDHCI_SECTOR_SIZE];
#else
    ULONG               BusNumber;
    ULONG               SlotNumber;
#endif
} EMMC_DEV_EXT, *PEMMC_DEV_EXT;

static VOID EmmcSetSense(PEMMC_DEV_EXT e, UCHAR key, UCHAR asc, UCHAR ascq) {
    e->LastSenseKey = key;
    e->LastAsc = asc;
    e->LastAscq = ascq;
}

static ULONG EmmcFillSense(PEMMC_DEV_EXT e, PVOID buf, ULONG bufLen) {
    UCHAR sense[18];
    ULONG i, n;
    for (i = 0u; i < sizeof(sense); i++) sense[i] = 0u;
    sense[0]  = 0x70u;
    sense[2]  = e->LastSenseKey;
    sense[7]  = 10u;
    sense[12] = e->LastAsc;
    sense[13] = e->LastAscq;
    n = (bufLen < sizeof(sense)) ? bufLen : sizeof(sense);
    ScsiPortMoveMemory(buf, sense, n);
    return n;
}

static VOID EmmcCompleteSrb(
    PVOID HwDeviceExtension,
    PSCSI_REQUEST_BLOCK Srb,
    UCHAR SrbStatus)
{
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;
    if (SrbStatus == SRB_STATUS_SUCCESS) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
    } else {
        Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
        if (Srb->SenseInfoBuffer && Srb->SenseInfoBufferLength >= 14u &&
            !(Srb->SrbFlags & SRB_FLAGS_DISABLE_AUTOSENSE)) {
            EmmcFillSense(e, Srb->SenseInfoBuffer, Srb->SenseInfoBufferLength);
            SrbStatus = (UCHAR)(SrbStatus | SRB_STATUS_AUTOSENSE_VALID);
        }
        Srb->SrbStatus = SrbStatus;
    }
    ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
    ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
}

/* Build a physical scatter/gather list for an SRB buffer using ScsiPortGetPhysicalAddress.
 * Returns TRUE if every segment is 32-bit physical, 4-byte aligned, and fits in maxEntries. */
static BOOLEAN EmmcBuildSgList(
    PVOID HwDeviceExtension,
    PSCSI_REQUEST_BLOCK Srb,
    ULONG totalBytes,
    sdhci_sg_entry_t *sg,
    ULONG maxEntries,
    ULONG *sgCountOut)
{
    PUCHAR curVa = (PUCHAR)Srb->DataBuffer;
    ULONG rem = totalBytes;
    ULONG count = 0u;

    if (!curVa || totalBytes == 0u || (totalBytes & 3u) != 0u) {
        return FALSE;
    }

    while (rem > 0u) {
        ULONG segLen = 0u;
        SCSI_PHYSICAL_ADDRESS pa;
        ULONG phys;
        ULONG chunk;

        pa = ScsiPortGetPhysicalAddress(HwDeviceExtension, Srb, curVa, &segLen);
#ifdef WIN2K
        if (segLen == 0u || pa.HighPart != 0) {
            return FALSE;
        }
#else
        if (segLen == 0u) {
            return FALSE;
        }
#endif
        phys = ScsiPortConvertPhysicalAddressToUlong(pa);
        if (phys == 0u || (phys & 3u) != 0u) {
            return FALSE;
        }

        chunk = (segLen > rem) ? rem : segLen;
        if ((chunk & 3u) != 0u) {
            return FALSE;
        }

        /* Coalesce physically adjacent segments up to 64 KiB */
        if (count > 0u &&
            sg[count - 1u].phys_addr + sg[count - 1u].len == phys &&
            sg[count - 1u].len + chunk <= SDHCI_ADMA2_MAX_DESC_LEN) {
            sg[count - 1u].len += chunk;
        } else {
            if (count >= maxEntries) {
                return FALSE;
            }
            sg[count].phys_addr = phys;
            sg[count].len = chunk;
            count++;
        }

        curVa += chunk;
        rem -= chunk;
    }

    *sgCountOut = count;
    return (count > 0u) ? TRUE : FALSE;
}

/* =========================================================================
 * SCSI Miniport Callbacks (shared Win98 / Win2000)
 * ========================================================================= */

#ifndef WIN2K
typedef ULONG (__cdecl *PFN_VMM_MAP_PHYS)(ULONG PhysAddr, ULONG nBytes, ULONG flags);

static PVOID EmmcMapPhysLinear(PEMMC_DEV_EXT e, ULONG physAddr, ULONG numBytes) {
    static const UCHAR mapPhysCode[22] = {
        0xFF, 0x74, 0x24, 0x0C,             /* push dword ptr [esp+12] (flags)    */
        0xFF, 0x74, 0x24, 0x0C,             /* push dword ptr [esp+12] (nBytes)   */
        0xFF, 0x74, 0x24, 0x0C,             /* push dword ptr [esp+12] (PhysAddr) */
        0xCD, 0x20,                         /* int  20h (VMMCall)                 */
        0x6C, 0x00, 0x01, 0x00,             /* dd   0001006Ch (_MapPhysToLinear)  */
        0x83, 0xC4, 0x0C,                   /* add  esp, 12                       */
        0xC3                                /* ret (EAX = linear addr or -1)      */
    };
    PFN_VMM_MAP_PHYS fn;
    ULONG lin;

    ScsiPortMoveMemory(e->MapPhysThunk, (PVOID)mapPhysCode, sizeof(mapPhysCode));
    fn = (PFN_VMM_MAP_PHYS)(PVOID)e->MapPhysThunk;
    lin = fn(physAddr, numBytes, 0u);
    if (lin == 0u || lin == 0xFFFFFFFFu) {
        return NULL;
    }
    return (PVOID)(ULONG_PTR)lin;
}
#endif

static ULONG NTAPI HwFindAdapter(
    PVOID HwDeviceExtension,
    PVOID Context,
    PVOID BusInformation,
    PCHAR ArgumentString,
    PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    PBOOLEAN Again)
{
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;
    PACCESS_RANGE range;
    PVOID uncached;
    USHORT pciHdr[4] = { 0, 0, 0, 0 };

    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;
    if (ConfigInfo->NumberOfAccessRanges == 0) {
        return SP_RETURN_NOT_FOUND;
    }

    range = &((*ConfigInfo->AccessRanges)[0]);
    e->MmioBase = (PUCHAR)ScsiPortGetDeviceBase(
        HwDeviceExtension,
        ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber,
        range->RangeStart,
        range->RangeLength,
        (BOOLEAN)!range->RangeInMemory);
    if (!e->MmioBase) {
        return SP_RETURN_ERROR;
    }

    /*
     * Windows 98 SE SCSIPORT.PDR returns IoAddress.LowPart verbatim from
     * ScsiPortGetDeviceBase without mapping high PCI MMIO BARs into linear
     * address space. Map BAR0 via VMM _MapPhysToLinear (0x0001006C).
     * On 64-bit XP x64, ScsiPortGetDeviceBase maps >4 GiB BARs natively.
     */
#ifndef _WIN64
    if (range->RangeInMemory && range->RangeStart.HighPart != 0) {
        return SP_RETURN_ERROR; /* 64-bit BAR placed above 4 GiB on 32-bit OS */
    }
#endif
#ifdef WIN2K
    e->BusNumber = ConfigInfo->SystemIoBusNumber;
    e->SlotNumber = ConfigInfo->SlotNumber;
#else
    if (range->RangeInMemory &&
        range->RangeStart.HighPart == 0 &&
        (ULONG_PTR)e->MmioBase == (ULONG_PTR)range->RangeStart.LowPart &&
        range->RangeStart.LowPart >= 0x00100000u) {
        ULONG mapLen = (range->RangeLength < 0x1000u) ? 0x1000u : range->RangeLength;
        PUCHAR mapped = (PUCHAR)EmmcMapPhysLinear(e, range->RangeStart.LowPart, mapLen);
        if (!mapped) {
            return SP_RETURN_ERROR;
        }
        e->MmioBase = mapped;
    }
#endif

    /* Inspect PCI Vendor/Device ID and ensure Memory Space, Bus Master, and INTx are enabled */
    {
        ULONG quirks = SDHCI_QUIRK_INTEL_EMMC | SDHCI_QUIRK_ASYNC_DEFER_READY;
        if (ScsiPortGetBusData(HwDeviceExtension,
                               PCIConfiguration,
                               ConfigInfo->SystemIoBusNumber,
                               ConfigInfo->SlotNumber,
                               pciHdr,
                               sizeof(pciHdr)) == sizeof(pciHdr)) {
            USHORT vid = pciHdr[0];
            USHORT did = pciHdr[1];
            USHORT pciCmd = pciHdr[2];
            USHORT want = (USHORT)((pciCmd | 0x0006u) & (USHORT)~0x0400u);
            if (vid == 0x8086u && did != 0x31CCu && did != 0x31CAu && did != 0x54C4u) {
                return SP_RETURN_NOT_FOUND;
            }
            if (vid == 0x8086u && did == 0x31CAu) {
                quirks = SDHCI_QUIRK_SD_CARD | SDHCI_QUIRK_ASYNC_DEFER_READY;
            }
            if (want != pciCmd) {
                ScsiPortSetBusDataByOffset(HwDeviceExtension,
                                           PCIConfiguration,
                                           ConfigInfo->SystemIoBusNumber,
                                           ConfigInfo->SlotNumber,
                                           &want,
                                           4,
                                           sizeof(want));
            }
        }

        ConfigInfo->NumberOfBuses = 1;
        ConfigInfo->MaximumNumberOfTargets = 1;
        if (ConfigInfo->Length >=
            FIELD_OFFSET(PORT_CONFIGURATION_INFORMATION, MaximumNumberOfLogicalUnits) + sizeof(UCHAR)) {
            ConfigInfo->MaximumNumberOfLogicalUnits = 1;
        }
        ConfigInfo->MaximumTransferLength = EMMC_MAX_TRANSFER_LEN;
        ConfigInfo->NumberOfPhysicalBreaks = EMMC_MAX_PHYS_BREAKS;
        ConfigInfo->Master = TRUE;
        ConfigInfo->Dma32BitAddresses = TRUE;
        ConfigInfo->ScatterGather = TRUE;
        ConfigInfo->NeedPhysicalAddresses = TRUE;
        ConfigInfo->MapBuffers = TRUE; /* Needed for INQUIRY/CAPACITY/MODE_SENSE and PIO fallback */
        ConfigInfo->CachesData = FALSE;
        ConfigInfo->AlignmentMask = 0x3u; /* 4-byte alignment hint for ADMA2 */

        sdhci_host_setup(&e->Host, e->MmioBase, quirks);
    }
    e->ActiveSrb = NULL;
    EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);

    /* Allocate physically contiguous uncached memory for the ADMA2 descriptor table */
    uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, EMMC_ADMA_UNCACHED_BYTES);
    if (uncached != NULL) {
        ULONG_PTR rawAddr = (ULONG_PTR)uncached;
        ULONG_PTR alignedAddr = (rawAddr + (EMMC_ADMA_ALIGN - 1u)) & ~(ULONG_PTR)(EMMC_ADMA_ALIGN - 1u);
        ULONG physLen = 0u;
        SCSI_PHYSICAL_ADDRESS pa = ScsiPortGetPhysicalAddress(
            HwDeviceExtension, NULL, (PVOID)alignedAddr, &physLen);
        ULONG physLow = ScsiPortConvertPhysicalAddressToUlong(pa);
#ifdef WIN2K
        if (pa.HighPart == 0 && physLow != 0u &&
            physLen >= EMMC_ADMA_DESCS * sizeof(sdhci_adma2_desc_t)) {
#else
        if (physLow != 0u &&
            physLen >= EMMC_ADMA_DESCS * sizeof(sdhci_adma2_desc_t)) {
#endif
            sdhci_attach_adma(&e->Host,
                              (sdhci_adma2_desc_t *)alignedAddr,
                              physLow,
                              EMMC_ADMA_DESCS);
        }
    }

    return SP_RETURN_FOUND;
}

static BOOLEAN NTAPI HwInitialize(PVOID HwDeviceExtension) {
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;
    e->ActiveSrb = NULL;
    /* Attempt init; keep controller started cleanly even if no media is populated */
    (void)sdhci_init(&e->Host);
    return TRUE;
}

static VOID EmmcResetControllerState(PEMMC_DEV_EXT e) {
    sdhci_abort_async(&e->Host);
    e->ActiveSrb = NULL;
    e->ErrPending = FALSE;
    e->PioMode = FALSE;
    e->PioDoneBlocks = 0u;
    (void)sdhci_init(&e->Host);
}

static BOOLEAN NTAPI HwResetBus(PVOID HwDeviceExtension, ULONG PathId) {
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;

    EmmcResetControllerState(e);

    ScsiPortCompleteRequest(HwDeviceExtension, (UCHAR)PathId, SP_UNTAGGED, SP_UNTAGGED, SRB_STATUS_BUS_RESET);
    ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
    return TRUE;
}

static VOID NTAPI EmmcErrorTimer(PVOID HwDeviceExtension);
static VOID NTAPI EmmcPioTimer(PVOID HwDeviceExtension);
static BOOLEAN NTAPI HwInterrupt(PVOID HwDeviceExtension);

/* Poll period and give-up point for an in-flight ADMA transfer. The watchdog
 * guarantees forward progress even if the interrupt is never delivered (INTx
 * unrouted on this board, lost edge, ...), which matters because this can be
 * the boot disk. */
#define EMMC_WD_PERIOD_US       20000u
#define EMMC_WD_MAX_TICKS       100u
#define EMMC_RDY_PERIOD_US      2000u
#define EMMC_RDY_MAX_TICKS      1250u
#define EMMC_PIO_CHUNK_BLOCKS   8u
#define EMMC_PIO_TICK_US        100u

static VOID EmmcStartPioFallback(
    PVOID HwDeviceExtension,
    PEMMC_DEV_EXT e,
    PSCSI_REQUEST_BLOCK Srb,
    BOOLEAN isWrite,
    ULONG lba,
    USHORT blocks)
{
    e->ActiveSrb = Srb;
    e->ActiveLba = lba;
    e->ActiveBlocks = blocks;
    e->ActiveIsWrite = isWrite;
    e->PioDoneBlocks = 0u;
    e->PioMode = TRUE;
    e->ErrPending = TRUE;
    ScsiPortNotification(RequestTimerCall, HwDeviceExtension, EmmcPioTimer, EMMC_PIO_TICK_US);
}

static VOID NTAPI EmmcPioTimer(PVOID HwDeviceExtension) {
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;
    PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;
    USHORT rem, chunk;
    PUCHAR buf;
    int rc;

    if (!srb || !e->PioMode || srb->DataBuffer == NULL || e->PioDoneBlocks >= e->ActiveBlocks) {
        e->ErrPending = FALSE;
        e->PioMode = FALSE;
        e->ActiveSrb = NULL;
        if (srb) {
            EmmcSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
            EmmcCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_ERROR);
        }
        return;
    }

    rem = (USHORT)(e->ActiveBlocks - e->PioDoneBlocks);
    chunk = (rem > EMMC_PIO_CHUNK_BLOCKS) ? (USHORT)EMMC_PIO_CHUNK_BLOCKS : rem;
    buf = (PUCHAR)srb->DataBuffer + (ULONG)e->PioDoneBlocks * SDHCI_SECTOR_SIZE;

#ifndef WIN2K
    {
        USHORT s;
        rc = SDHCI_OK;
        for (s = 0u; s < chunk; s++) {
            PUCHAR srbPtr = buf + (ULONG)s * SDHCI_SECTOR_SIZE;
            if (e->ActiveIsWrite) {
                ScsiPortWriteRegisterBufferUchar(e->PioBounce, srbPtr, SDHCI_SECTOR_SIZE);
            }
            rc = sdhci_rw_pio(&e->Host,
                              e->ActiveIsWrite ? 1 : 0,
                              e->ActiveLba + (ULONG)e->PioDoneBlocks + (ULONG)s,
                              1u,
                              e->PioBounce);
            if (rc != SDHCI_OK) {
                break;
            }
            if (!e->ActiveIsWrite) {
                ScsiPortReadRegisterBufferUchar(e->PioBounce, srbPtr, SDHCI_SECTOR_SIZE);
            }
        }
    }
#else
    rc = sdhci_rw_pio(&e->Host,
                      e->ActiveIsWrite ? 1 : 0,
                      e->ActiveLba + (ULONG)e->PioDoneBlocks,
                      chunk,
                      buf);
#endif
    if (rc != SDHCI_OK) {
        e->ErrPending = FALSE;
        e->PioMode = FALSE;
        e->ActiveSrb = NULL;
        EmmcSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
        EmmcCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_ERROR);
        return;
    }

    e->PioDoneBlocks = (USHORT)(e->PioDoneBlocks + chunk);
    if (e->PioDoneBlocks < e->ActiveBlocks) {
        ScsiPortNotification(RequestTimerCall, HwDeviceExtension, EmmcPioTimer, EMMC_PIO_TICK_US);
        return;
    }

    e->ErrPending = FALSE;
    e->PioMode = FALSE;
    e->ActiveSrb = NULL;
    EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
    EmmcCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_SUCCESS);
}

static VOID NTAPI EmmcWatchdog(PVOID HwDeviceExtension) {
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;

    if (e->ActiveSrb == NULL || e->PioMode) {
        return;
    }

    if (e->Host.async_wait_ready) {
        int ready = sdhci_poll_card_ready_once(&e->Host);
        if (ready == 1) {
            PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;
            e->Host.async_wait_ready = 0u;
            e->ActiveSrb = NULL;
            EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
            EmmcCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_SUCCESS);
            return;
        }
        if (ready == 0 && ++e->WdTicks < EMMC_RDY_MAX_TICKS) {
            ScsiPortNotification(RequestTimerCall, HwDeviceExtension, EmmcWatchdog, EMMC_RDY_PERIOD_US);
            return;
        }
        e->Host.async_wait_ready = 0u;
        sdhci_abort_async(&e->Host);
        EmmcStartPioFallback(HwDeviceExtension, e, e->ActiveSrb, e->ActiveIsWrite,
                             e->ActiveLba, e->ActiveBlocks);
        return;
    }

    /* Complete via the normal ISR path if the controller has finished. */
    (void)HwInterrupt(HwDeviceExtension);
    if (e->ActiveSrb == NULL || e->ErrPending || e->Host.async_wait_ready) {
        return;
    }

    if (++e->WdTicks >= EMMC_WD_MAX_TICKS) {
        /* Transfer is stuck: abort and redo it via chunked timer-driven PIO. */
        sdhci_abort_async(&e->Host);
        EmmcStartPioFallback(HwDeviceExtension, e, e->ActiveSrb, e->ActiveIsWrite,
                             e->ActiveLba, e->ActiveBlocks);
        return;
    }
    ScsiPortNotification(RequestTimerCall, HwDeviceExtension, EmmcWatchdog, EMMC_WD_PERIOD_US);
}

static VOID NTAPI EmmcErrorTimer(PVOID HwDeviceExtension) {
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;
    PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;

    if (!srb || srb->DataBuffer == NULL) {
        e->ErrPending = FALSE;
        e->ActiveSrb = NULL;
        if (srb) {
            EmmcSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
            EmmcCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_ERROR);
        }
        return;
    }

    /* Perform error recovery outside DIRQL ISR, then retry via chunked PIO */
    sdhci_abort_async(&e->Host);
    EmmcStartPioFallback(HwDeviceExtension, e, srb, e->ActiveIsWrite,
                         e->ActiveLba, e->ActiveBlocks);
}

static BOOLEAN NTAPI HwInterrupt(PVOID HwDeviceExtension) {
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;
    int completed = 0;
    int xferStatus = SDHCI_OK;

    if (!sdhci_handle_irq(&e->Host, &completed, &xferStatus)) {
        return FALSE;
    }

    if (completed && e->ActiveSrb != NULL) {
        PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;

        if (xferStatus == SDHCI_OK) {
            e->ActiveSrb = NULL;
            EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
            EmmcCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_SUCCESS);
        } else {
            /* Defer error recovery / PIO fallback out of DIRQL ISR */
            e->ErrPending = TRUE;
            ScsiPortNotification(RequestTimerCall, HwDeviceExtension, EmmcErrorTimer, 1000u);
        }
    } else if (!completed && e->Host.async_wait_ready && e->ActiveSrb != NULL) {
        /* Write DMA finished, card still in PRG state: poll CMD13 on 2ms timer */
        e->WdTicks = 0u;
        ScsiPortNotification(RequestTimerCall, HwDeviceExtension, EmmcWatchdog, EMMC_RDY_PERIOD_US);
    }

    return TRUE;
}

static BOOLEAN EmmcHandleReadWrite(
    PVOID HwDeviceExtension,
    PEMMC_DEV_EXT e,
    PSCSI_REQUEST_BLOCK Srb,
    BOOLEAN isWrite,
    ULONG lba,
    USHORT blocks)
{
    ULONG totalBytes = (ULONG)blocks * SDHCI_SECTOR_SIZE;

    if (blocks == 0u) {
        EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        EmmcCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
        return TRUE;
    }

    if (!e->Host.card_ready) {
        EmmcSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
        EmmcCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
        return TRUE;
    }

    if (e->Host.sector_count == 0u ||
        lba >= e->Host.sector_count || (ULONG)blocks > e->Host.sector_count - lba) {
        EmmcSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0u);
        EmmcCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
        return TRUE;
    }

    if (Srb->DataTransferLength < totalBytes) {
        EmmcSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        EmmcCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_DATA_OVERRUN);
        return TRUE;
    }

    if (!Srb->DataBuffer) {
        EmmcSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_NO_ASC, 0u);
        EmmcCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_INVALID_REQUEST);
        return TRUE;
    }

    /* Fast path: interrupt-driven ADMA2 scatter/gather DMA */
    if (e->Host.use_adma2) {
        ULONG sgCount = 0u;

        if (EmmcBuildSgList(HwDeviceExtension, Srb, totalBytes, e->SgBuf, EMMC_ADMA_DESCS, &sgCount)) {
            e->ActiveSrb = Srb;
            e->ActiveLba = lba;
            e->ActiveBlocks = blocks;
            e->ActiveIsWrite = isWrite;

            if (sdhci_start_adma_sg(&e->Host, isWrite ? 1 : 0, lba, blocks, e->SgBuf, sgCount) == SDHCI_OK) {
                /* Transfer is in flight; HwInterrupt (or the watchdog) completes it */
                e->WdTicks = 0u;
                ScsiPortNotification(RequestTimerCall, HwDeviceExtension, EmmcWatchdog, EMMC_WD_PERIOD_US);
                return TRUE;
            }
            e->ActiveSrb = NULL;
        }
    }

    /* Fallback path: chunked timer-driven PIO transfer (avoids blocking HwStartIo) */
    EmmcStartPioFallback(HwDeviceExtension, e, Srb, isWrite, lba, blocks);
    return TRUE;
}

static BOOLEAN NTAPI HwStartIo(PVOID HwDeviceExtension, PSCSI_REQUEST_BLOCK Srb) {
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;
    UCHAR status = SRB_STATUS_SUCCESS;

    if (Srb->Function == SRB_FUNCTION_RESET_BUS) {
        PSCSI_REQUEST_BLOCK aborted = e->ActiveSrb;
        EmmcResetControllerState(e);
        if (aborted != NULL && aborted != Srb) {
            aborted->SrbStatus = SRB_STATUS_BUS_RESET;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, aborted);
        }
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
        return TRUE;
    }

    if (e->ActiveSrb != NULL) {
        /* Complete only this SRB as BUSY; do NOT call NextRequest while active I/O is pending */
        Srb->SrbStatus = SRB_STATUS_BUSY;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        return TRUE;
    }

    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI) {
        if (Srb->Function == SRB_FUNCTION_FLUSH || Srb->Function == SRB_FUNCTION_SHUTDOWN) {
            if (e->Host.card_ready) {
                (void)sdhci_flush_cache(&e->Host);
            }
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else if (Srb->Function == SRB_FUNCTION_RESET_DEVICE ||
                   Srb->Function == SRB_FUNCTION_RESET_LOGICAL_UNIT) {
            EmmcResetControllerState(e);
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else if (Srb->Function == SRB_FUNCTION_ABORT_COMMAND) {
            Srb->SrbStatus = SRB_STATUS_ABORT_FAILED;
        } else {
            Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        }
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
        return TRUE;
    }

    if (Srb->PathId != 0 || Srb->TargetId != 0 || Srb->Lun != 0) {
        Srb->SrbStatus = SRB_STATUS_SELECTION_TIMEOUT;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
        return TRUE;
    }

    switch (Srb->Cdb[0]) {
    case SCSIOP_INQUIRY: {
        static const UCHAR inqEmmc[36] = {
            0x00, 0x00, 0x02, 0x02, 31, 0, 0, 0,
            'I','N','T','E','L',' ',' ',' ',
            'G','e','m','i','n','i','L','a','k','e',' ','e','M','M','C',' ',
            '2','.','0',' '
        };
        static const UCHAR inqSd[36] = {
            0x00, 0x80, 0x02, 0x02, 31, 0, 0, 0,
            'I','N','T','E','L',' ',' ',' ',
            'G','e','m','i','n','i','L','a','k','e',' ','S','D',' ',' ',' ',
            '2','.','0',' '
        };
        const UCHAR *inq = e->Host.is_sd ? inqSd : inqEmmc;
        if (!e->Host.card_ready) {
            Srb->SrbStatus = SRB_STATUS_SELECTION_TIMEOUT;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
            ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
            return TRUE;
        }
        /* Reject EVPD / CmdDt queries cleanly for Win2k disk.sys / mountmgr */
        if ((Srb->Cdb[1] & 0x03u) != 0u) {
            status = SRB_STATUS_ERROR;
            EmmcSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_CDB_FIELD, 0u);
            break;
        }
        if (Srb->DataBuffer && Srb->DataTransferLength > 0) {
            ULONG n = Srb->DataTransferLength < sizeof(inqEmmc) ? Srb->DataTransferLength : sizeof(inqEmmc);
            ScsiPortMoveMemory(Srb->DataBuffer, (PVOID)inq, n);
            Srb->DataTransferLength = n;
        }
        EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;
    }

    case SCSIOP_REQUEST_SENSE: {
        if (Srb->DataBuffer && Srb->DataTransferLength > 0) {
            Srb->DataTransferLength = EmmcFillSense(e, Srb->DataBuffer, Srb->DataTransferLength);
        }
        EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;
    }

    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_MEDIUM_REMOVAL:
        if (e->Host.card_ready) {
            status = SRB_STATUS_SUCCESS;
            EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        } else {
            status = SRB_STATUS_ERROR;
            EmmcSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
        }
        break;

    case SCSIOP_SYNCHRONIZE_CACHE:
        if (!e->Host.card_ready) {
            status = SRB_STATUS_ERROR;
            EmmcSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
        } else if (sdhci_flush_cache(&e->Host) != SDHCI_OK) {
            status = SRB_STATUS_ERROR;
            EmmcSetSense(e, SENSE_HARDWARE_ERROR, ASC_NO_ASC, 0u);
        } else {
            EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        }
        break;

    case SCSIOP_VERIFY: {
        ULONG lba = ((ULONG)Srb->Cdb[2] << 24) | ((ULONG)Srb->Cdb[3] << 16) |
                    ((ULONG)Srb->Cdb[4] << 8) | ((ULONG)Srb->Cdb[5]);
        USHORT blocks = (USHORT)(((USHORT)Srb->Cdb[7] << 8) | Srb->Cdb[8]);
        if (!e->Host.card_ready) {
            status = SRB_STATUS_ERROR;
            EmmcSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
        } else if (blocks > 0u &&
                   (e->Host.sector_count == 0u ||
                    lba >= e->Host.sector_count || (ULONG)blocks > e->Host.sector_count - lba)) {
            status = SRB_STATUS_ERROR;
            EmmcSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0u);
        } else {
            EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        }
        break;
    }

    case SCSIOP_READ_CAPACITY: {
        PUCHAR out = (PUCHAR)Srb->DataBuffer;
        ULONG lastLba = (e->Host.sector_count > 0u) ? (e->Host.sector_count - 1u) : 0u;
        if (!e->Host.card_ready) {
            status = SRB_STATUS_ERROR;
            EmmcSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
        } else if (!out || Srb->DataTransferLength < 8u) {
            status = SRB_STATUS_DATA_OVERRUN;
            EmmcSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        } else {
            out[0] = (UCHAR)(lastLba >> 24);
            out[1] = (UCHAR)(lastLba >> 16);
            out[2] = (UCHAR)(lastLba >> 8);
            out[3] = (UCHAR)(lastLba);
            out[4] = 0x00;
            out[5] = 0x00;
            out[6] = 0x02;
            out[7] = 0x00; /* 512 bytes/sector */
            Srb->DataTransferLength = 8;
            EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        }
        break;
    }

    case SCSIOP_MODE_SENSE: {
        PUCHAR out = (PUCHAR)Srb->DataBuffer;
        ULONG i;
        if (out) {
            ULONG n = Srb->DataTransferLength < 4u ? Srb->DataTransferLength : 4u;
            for (i = 0u; i < n; i++) out[i] = 0;
            if (n >= 4u) out[0] = 3; /* Mode data length */
            Srb->DataTransferLength = n;
        }
        EmmcSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;
    }

    case SCSIOP_READ6:
    case SCSIOP_WRITE6: {
        ULONG lba = (((ULONG)Srb->Cdb[1] & 0x1Fu) << 16) |
                    ((ULONG)Srb->Cdb[2] << 8) | ((ULONG)Srb->Cdb[3]);
        USHORT blocks = Srb->Cdb[4] ? (USHORT)Srb->Cdb[4] : 256u;
        BOOLEAN isWrite = (Srb->Cdb[0] == SCSIOP_WRITE6) ? TRUE : FALSE;
        return EmmcHandleReadWrite(HwDeviceExtension, e, Srb, isWrite, lba, blocks);
    }

    case SCSIOP_READ:
    case SCSIOP_WRITE: {
        ULONG lba = ((ULONG)Srb->Cdb[2] << 24) | ((ULONG)Srb->Cdb[3] << 16) |
                    ((ULONG)Srb->Cdb[4] << 8) | ((ULONG)Srb->Cdb[5]);
        USHORT blocks = (USHORT)(((USHORT)Srb->Cdb[7] << 8) | Srb->Cdb[8]);
        BOOLEAN isWrite = (Srb->Cdb[0] == SCSIOP_WRITE) ? TRUE : FALSE;
        return EmmcHandleReadWrite(HwDeviceExtension, e, Srb, isWrite, lba, blocks);
    }

    default:
        status = SRB_STATUS_INVALID_REQUEST;
        EmmcSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        break;
    }

    EmmcCompleteSrb(HwDeviceExtension, Srb, status);
    return TRUE;
}

#if defined(WIN2K) && !defined(WINNT4)
static SCSI_ADAPTER_CONTROL_STATUS NTAPI EmmcAdapterControl(
    PVOID HwDeviceExtension,
    SCSI_ADAPTER_CONTROL_TYPE ControlType,
    PVOID Parameters)
{
    PEMMC_DEV_EXT e = (PEMMC_DEV_EXT)HwDeviceExtension;

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (!list) return ScsiAdapterControlUnsuccessful;
        if (list->MaxControlType > (ULONG)ScsiQuerySupportedControlTypes)
            list->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        if (list->MaxControlType > (ULONG)ScsiStopAdapter)
            list->SupportedTypeList[ScsiStopAdapter] = TRUE;
        if (list->MaxControlType > (ULONG)ScsiRestartAdapter)
            list->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        return ScsiAdapterControlSuccess;
    }
    case ScsiStopAdapter:
        ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NULL, 0);
        sdhci_abort_async(&e->Host);
        if (e->Host.card_ready) {
            (void)sdhci_flush_cache(&e->Host);
        }
        e->ActiveSrb = NULL;
        e->ErrPending = FALSE;
        e->PioMode = FALSE;
        return ScsiAdapterControlSuccess;
    case ScsiRestartAdapter: {
        USHORT pciHdr[4] = { 0, 0, 0, 0 };
        if (ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration,
                               e->BusNumber, e->SlotNumber,
                               pciHdr, sizeof(pciHdr)) == sizeof(pciHdr)) {
            USHORT want = (USHORT)((pciHdr[2] | 0x0006u) & (USHORT)~0x0400u);
            if (want != pciHdr[2]) {
                ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                           e->BusNumber, e->SlotNumber,
                                           &want, 4u, sizeof(want));
            }
        }
        (void)sdhci_init(&e->Host);
        return ScsiAdapterControlSuccess;
    }
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}
#endif

ULONG NTAPI DriverEntry(PVOID DriverObject, PVOID RegistryPath) {
    HW_INITIALIZATION_DATA hwInit;
    UCHAR ven[5] = "8086";
    UCHAR devEmmc[5] = "31CC";
    UCHAR devSd[5] = "31CA";
    UCHAR devAdln[5] = "54C4";
    ULONG i, rc1, rc2, rc3;
    PUCHAR p = (PUCHAR)&hwInit;

    for (i = 0u; i < sizeof(hwInit); i++) p[i] = 0;

#if defined(WIN2K) && !defined(WINNT4)
    hwInit.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    hwInit.HwAdapterControl = EmmcAdapterControl;
#else
    /* Exact Win98 / NT4 76-byte HW_INITIALIZATION_DATA size (excludes Win2k HwAdapterControl) */
    hwInit.HwInitializationDataSize = FIELD_OFFSET(HW_INITIALIZATION_DATA, HwAdapterControl);
#endif
    hwInit.AdapterInterfaceType = PCIBus;
    hwInit.HwInitialize = HwInitialize;
    hwInit.HwStartIo = HwStartIo;
    hwInit.HwInterrupt = HwInterrupt;
    hwInit.HwFindAdapter = HwFindAdapter;
    hwInit.HwResetBus = HwResetBus;
    hwInit.DeviceExtensionSize = sizeof(EMMC_DEV_EXT);
    hwInit.NumberOfAccessRanges = 1;
    hwInit.MapBuffers = TRUE;
    hwInit.NeedPhysicalAddresses = TRUE;
    hwInit.AutoRequestSense = TRUE;
    hwInit.VendorId = ven;
    hwInit.VendorIdLength = 4;
    hwInit.DeviceId = devEmmc;
    hwInit.DeviceIdLength = 4;

    rc1 = ScsiPortInitialize(DriverObject, RegistryPath, &hwInit, NULL);
    hwInit.DeviceId = devSd;
    rc2 = ScsiPortInitialize(DriverObject, RegistryPath, &hwInit, NULL);
    hwInit.DeviceId = devAdln;
    rc3 = ScsiPortInitialize(DriverObject, RegistryPath, &hwInit, NULL);
    return (rc1 == 0u || rc2 == 0u || rc3 == 0u) ? 0u : rc1;
}
