/*
 * nvme98.c - Windows 98 / 98SE / Win2k / XP / XP x64 SCSI Miniport Driver for NVMe
 * Hardware: PCI\VEN_8086&DEV_F1A5 (Intel SSD 600p) and generic PCI\CC_010802
 *
 * Deployed as \WINDOWS\SYSTEM\IOSUBSYS\nvme98.mpd (Win98) or
 * \WINNT\SYSTEM32\DRIVERS\nvme2k.sys (Win2k / XP / XP x64, Start=0 boot-capable).
 * Imports ONLY scsiport.sys.
 *
 * Performance & Stability Features:
 *   - Tagged Command Queuing (QD=32 on Win2k/XP/XP x64; QD=1 on Win98 SE)
 *   - Native 64-bit DMA on XP x64 / PAE (SCSI_DMA64_MINIPORT_SUPPORTED)
 *   - Zero-copy 64-bit PRP1/PRP2 + per-slot 256-byte PRP lists (no 4K crossings)
 *   - Batched CQE draining with single IOCQ doorbell write per interrupt
 *   - Explicit PCI MSI/MSI-X capability disable + INTx enable on all OSes
 *   - MDTS-aware transfer guard + 4 KiB bounce fallback for unaligned buffers
 */
#if !defined(_AMD64_) && !defined(_X86_)
#define _X86_ 1
#endif

#include <ntdef.h>
#include <miniport.h>
#include <srb.h>
#include <scsi.h>

#include "nvme_core.h"

#define NVME_MAX_TRANSFER_LEN       65536u  /* 64 KiB per SRB (<=17 pages -> never touches 0xFF8 PRP slot end, fits MDTS>=4) */
#define NVME_MAX_PHYS_BREAKS        16u     /* <= 17 SG segments (16 PRP-list entries + PRP1) */
#define NVME_DMA_UNCACHED_BYTES     (NVME_DMA_BYTES + NVME_PAGE_SIZE)

#ifdef WIN2K
#define NVME_PORT_SLOTS             NVME_MAX_SLOTS /* 32 concurrent tagged commands */
#else
#define NVME_PORT_SLOTS             1u             /* Win98 SE SCSIPORT stays strictly QD=1 */
#endif

#define NVME_WD_PERIOD_US           20000u  /* 20 ms watchdog poll */
#define NVME_WD_MAX_TICKS           250u    /* 5 s per-slot timeout */
#define NVME_BOUNCE_TICK_US         100u

#ifndef SCSIOP_READ16
#define SCSIOP_READ16               0x88u
#endif
#ifndef SCSIOP_WRITE16
#define SCSIOP_WRITE16              0x8Au
#endif
#ifndef SCSIOP_READ_CAPACITY16
#define SCSIOP_READ_CAPACITY16      0x9Eu
#endif
#ifndef SCSIOP_MODE_SENSE10
#define SCSIOP_MODE_SENSE10         0x5Au
#endif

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

typedef struct _NVME_DEV_EXT {
    PUCHAR              MmioBase;
    nvme_dev_t          Dev;

    /* Tagged I/O slot table (slot i <-> NVMe CID i+1) */
    PSCSI_REQUEST_BLOCK SlotSrb[NVME_PORT_SLOTS];
    USHORT              SlotTicks[NVME_PORT_SLOTS];
    BOOLEAN             SlotUntagged[NVME_PORT_SLOTS];
    ULONG               MaxSlots;
    ULONG               InFlightCount;
    ULONG               NextSlotHint;
    BOOLEAN             UntaggedActive;
    BOOLEAN             DrainForBarrier;
    BOOLEAN             WatchdogArmed;

    /* Chunked 4 KiB bounce fallback for rare non-aligned / >MDTS SRBs */
    PSCSI_REQUEST_BLOCK BounceSrb;
    BOOLEAN             BounceMode;
    BOOLEAN             BounceIsWrite;
    ULONGLONG           BounceLba;
    ULONG               BounceTotalBlocks;
    ULONG               BounceDoneBlocks;

    UCHAR               LastSenseKey;
    UCHAR               LastAsc;
    UCHAR               LastAscq;

    nvme_sg_entry_t     SgBuf[NVME_MAX_PHYS_BREAKS + 4u];
    ULONG               BusNumber;
    ULONG               SlotNumber;
#ifndef WIN2K
    UCHAR               MapPhysThunk[32];
#endif
} NVME_DEV_EXT, *PNVME_DEV_EXT;

static VOID NvmeSetSense(PNVME_DEV_EXT e, UCHAR key, UCHAR asc, UCHAR ascq) {
    e->LastSenseKey = key;
    e->LastAsc = asc;
    e->LastAscq = ascq;
}

static ULONG NvmeFillSense(PNVME_DEV_EXT e, PVOID buf, ULONG bufLen) {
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

static BOOLEAN NvmeIsTaggedSrb(PSCSI_REQUEST_BLOCK Srb) {
#ifdef WIN2K
    return (Srb->QueueTag != SP_UNTAGGED &&
            (Srb->SrbFlags & SRB_FLAGS_QUEUE_ACTION_ENABLE) != 0u) ? TRUE : FALSE;
#else
    UNREFERENCED_PARAMETER(Srb);
    return FALSE;
#endif
}

static VOID NvmeSignalNext(PVOID HwDeviceExtension, PNVME_DEV_EXT e) {
    if (e->BounceMode) return;
#ifdef WIN2K
    if (e->DrainForBarrier) {
        if (e->InFlightCount > 0u) {
            return; /* Let in-flight slots reach 0 before waking scsiport (avoids BUSY retry exhaustion) */
        }
        e->DrainForBarrier = FALSE;
    }
    if (!e->UntaggedActive && e->InFlightCount < e->MaxSlots) {
        ScsiPortNotification(NextLuRequest, HwDeviceExtension, 0u, 0u, 0u);
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
    } else if (e->InFlightCount < e->MaxSlots) {
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
    }
#else
    if (e->InFlightCount == 0u) {
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
    }
#endif
}

static VOID NvmeCompleteSrbOnly(PVOID HwDeviceExtension, PNVME_DEV_EXT e,
                                PSCSI_REQUEST_BLOCK Srb, UCHAR SrbStatus)
{
    if (SrbStatus == SRB_STATUS_SUCCESS) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
    } else {
        Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
        if (Srb->SenseInfoBuffer && Srb->SenseInfoBufferLength >= 14u &&
            !(Srb->SrbFlags & SRB_FLAGS_DISABLE_AUTOSENSE)) {
            NvmeFillSense(e, Srb->SenseInfoBuffer, Srb->SenseInfoBufferLength);
            SrbStatus = (UCHAR)(SrbStatus | SRB_STATUS_AUTOSENSE_VALID);
        }
        Srb->SrbStatus = SrbStatus;
    }
    ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
}

static VOID NvmeCompleteSrb(PVOID HwDeviceExtension, PSCSI_REQUEST_BLOCK Srb, UCHAR SrbStatus) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    NvmeCompleteSrbOnly(HwDeviceExtension, e, Srb, SrbStatus);
    NvmeSignalNext(HwDeviceExtension, e);
}

static VOID NvmeDisableMsiAndEnableIntx(PVOID HwDeviceExtension, ULONG bus, ULONG slot) {
    UCHAR cfg[256];
    ULONG len, hops;
    USHORT pciCmd, pciSts, wantCmd;
    UCHAR capPtr;

    len = ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration, bus, slot, cfg, sizeof(cfg));
    if (len < 0x38u) {
        return;
    }

    pciCmd = (USHORT)cfg[4] | ((USHORT)cfg[5] << 8);
    pciSts = (USHORT)cfg[6] | ((USHORT)cfg[7] << 8);
    wantCmd = (USHORT)((pciCmd | 0x0006u) & (USHORT)~0x0400u);
    if (wantCmd != pciCmd) {
        ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                   bus, slot, &wantCmd, 4u, sizeof(wantCmd));
    }
    if (!(pciSts & 0x0010u)) {
        return; /* No PCI Capabilities List */
    }

    capPtr = (UCHAR)(cfg[0x34] & 0xFCu);
    for (hops = 0u; hops < 48u && capPtr >= 0x40u && ((ULONG)capPtr + 4u) <= len; hops++) {
        UCHAR capId   = cfg[capPtr];
        UCHAR nextCap = (UCHAR)(cfg[capPtr + 1u] & 0xFCu);
        USHORT ctl    = (USHORT)cfg[capPtr + 2u] | ((USHORT)cfg[capPtr + 3u] << 8);

        if (capId == 0x05u && (ctl & 0x0001u)) {
            /* MSI Capability: clear MSI Enable (bit 0) */
            USHORT newCtl = (USHORT)(ctl & (USHORT)~0x0001u);
            ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                       bus, slot, &newCtl, (ULONG)capPtr + 2u, sizeof(newCtl));
        } else if (capId == 0x11u && (ctl & 0x8000u)) {
            /* MSI-X Capability: clear MSI-X Enable (bit 15) */
            USHORT newCtl = (USHORT)(ctl & (USHORT)~0x8000u);
            ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                       bus, slot, &newCtl, (ULONG)capPtr + 2u, sizeof(newCtl));
        }

        if (nextCap == 0u || nextCap == capPtr) {
            break;
        }
        capPtr = nextCap;
    }
}

#ifndef WIN2K
static PVOID NvmeMapPhysLinear(PNVME_DEV_EXT e, ULONG physAddr, ULONG byteLen) {
    typedef ULONG (__cdecl *MAP_PHYS_FN)(ULONG phys, ULONG nbytes, ULONG flags);
    static const UCHAR tmpl[20] = {
        0xFF, 0x74, 0x24, 0x0C,
        0xFF, 0x74, 0x24, 0x0C,
        0xFF, 0x74, 0x24, 0x0C,
        0xCD, 0x20,
        0x6C, 0x00, 0x01, 0x00,
        0x83, 0xC4
    };
    ULONG i, lin;
    MAP_PHYS_FN fn;

    for (i = 0u; i < 20u; i++) e->MapPhysThunk[i] = tmpl[i];
    e->MapPhysThunk[20] = 0x0Cu;
    e->MapPhysThunk[21] = 0xC3u;

    fn = (MAP_PHYS_FN)(PVOID)e->MapPhysThunk;
    lin = fn(physAddr, byteLen, 0u);
    if (lin == 0xFFFFFFFFu || lin == 0u) return NULL;
    return (PVOID)(ULONG_PTR)lin;
}
#endif

static BOOLEAN NvmeBuildSgList(
    PVOID HwDeviceExtension,
    PSCSI_REQUEST_BLOCK Srb,
    ULONG totalBytes,
    nvme_sg_entry_t *sg,
    ULONG maxEntries,
    ULONG *countOut)
{
    PUCHAR va = (PUCHAR)Srb->DataBuffer;
    ULONG remaining = totalBytes;
    ULONG count = 0u;

    if (!va || totalBytes == 0u) return FALSE;

    while (remaining > 0u) {
        ULONG segLen = 0u;
        SCSI_PHYSICAL_ADDRESS pa;
        uint64_t phys64;

        if (count >= maxEntries) return FALSE;

        pa = ScsiPortGetPhysicalAddress(HwDeviceExtension, Srb, va, &segLen);
        phys64 = ((uint64_t)(ULONG)pa.HighPart << 32) | (uint64_t)(ULONG)pa.LowPart;
        if (phys64 == 0u || segLen == 0u) return FALSE;
        if (segLen > remaining) segLen = remaining;

        sg[count].phys_addr = phys64;
        sg[count].len = segLen;
        count++;
        va += segLen;
        remaining -= segLen;
    }

    *countOut = count;
    return (count > 0u) ? TRUE : FALSE;
}

static VOID NTAPI NvmeWatchdog(PVOID HwDeviceExtension);

static VOID NvmeEnsureWatchdog(PVOID HwDeviceExtension, PNVME_DEV_EXT e) {
    if (!e->WatchdogArmed && e->InFlightCount > 0u && !e->BounceMode) {
        e->WatchdogArmed = TRUE;
        ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NvmeWatchdog, NVME_WD_PERIOD_US);
    }
}

static LONG NvmeAllocSlot(PNVME_DEV_EXT e) {
    ULONG i, limit = e->MaxSlots;
    if (limit == 0u || e->InFlightCount >= limit) return -1;
    for (i = 0u; i < limit; i++) {
        ULONG idx = (e->NextSlotHint + i) % limit;
        if (e->SlotSrb[idx] == NULL) {
            e->NextSlotHint = (idx + 1u) % limit;
            return (LONG)idx;
        }
    }
    return -1;
}

static VOID NvmeClearAllSlots(PNVME_DEV_EXT e) {
    ULONG i;
    for (i = 0u; i < NVME_PORT_SLOTS; i++) {
        e->SlotSrb[i] = NULL;
        e->SlotTicks[i] = 0u;
        e->SlotUntagged[i] = FALSE;
    }
    e->InFlightCount = 0u;
    e->NextSlotHint = 0u;
    e->UntaggedActive = FALSE;
    e->DrainForBarrier = FALSE;
    e->WatchdogArmed = FALSE;
    e->BounceSrb = NULL;
    e->BounceMode = FALSE;
}

/* Drain all ready CQEs, complete matching SRBs, and ring IOCQ doorbell ONCE */
static BOOLEAN NvmeDrainCompletions(PVOID HwDeviceExtension, PNVME_DEV_EXT e) {
    uint16_t slot = 0xFFFFu;
    int st = NVME_OK;
    BOOLEAN any = FALSE;

    while (nvme_poll_cqe(&e->Dev, &slot, &st) > 0) {
        any = TRUE;
        if (slot < e->MaxSlots && e->SlotSrb[slot] != NULL) {
            PSCSI_REQUEST_BLOCK srb = e->SlotSrb[slot];
            e->SlotSrb[slot] = NULL;
            e->SlotTicks[slot] = 0u;
            if (e->SlotUntagged[slot]) {
                e->SlotUntagged[slot] = FALSE;
                e->UntaggedActive = FALSE;
            }
            if (e->InFlightCount > 0u) e->InFlightCount--;

            if (st == NVME_OK) {
                NvmeCompleteSrbOnly(HwDeviceExtension, e, srb, SRB_STATUS_SUCCESS);
            } else {
                NvmeSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
                NvmeCompleteSrbOnly(HwDeviceExtension, e, srb, SRB_STATUS_ERROR);
            }
        }
    }

    if (any) {
        nvme_commit_cq(&e->Dev);
    }
    return any;
}

/* Synchronously wait for all in-flight tagged commands to complete (used on Shutdown/Stop) */
static VOID NvmeWaitInFlight(PVOID HwDeviceExtension, PNVME_DEV_EXT e) {
    ULONG spins = 200000u; /* up to 2 s */
    while (e->InFlightCount > 0u && spins-- > 0u) {
        if (!NvmeDrainCompletions(HwDeviceExtension, e)) {
            ScsiPortStallExecution(10u);
        }
    }
}

static VOID NvmeFinishBounce(PVOID HwDeviceExtension, PNVME_DEV_EXT e, int nvmeStatus) {
    PSCSI_REQUEST_BLOCK srb = e->BounceSrb;
    e->BounceSrb = NULL;
    e->BounceMode = FALSE;
    if (!srb) return;

    if (nvmeStatus == NVME_OK) {
        NvmeCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_SUCCESS);
    } else {
        NvmeSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
        NvmeCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_ERROR);
    }
}

static VOID NTAPI NvmeBounceTimer(PVOID HwDeviceExtension) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    PSCSI_REQUEST_BLOCK srb = e->BounceSrb;
    ULONG blkPerPage, rem, chunk;
    ULONG byteOff, byteLen;
    nvme_sg_entry_t sg;
    int rc;

    if (!srb || !e->BounceMode || !srb->DataBuffer || e->BounceDoneBlocks >= e->BounceTotalBlocks) {
        NvmeFinishBounce(HwDeviceExtension, e, NVME_ERR_IO);
        return;
    }

    blkPerPage = NVME_PAGE_SIZE >> e->Dev.lba_shift;
    if (blkPerPage == 0u) blkPerPage = 1u;
    rem = e->BounceTotalBlocks - e->BounceDoneBlocks;
    chunk = (rem > blkPerPage) ? blkPerPage : rem;
    byteOff = e->BounceDoneBlocks << e->Dev.lba_shift;
    byteLen = chunk << e->Dev.lba_shift;

    if (e->BounceIsWrite) {
        ScsiPortMoveMemory(e->Dev.scratch_va, (PUCHAR)srb->DataBuffer + byteOff, byteLen);
    }

    sg.phys_addr = e->Dev.scratch_phys;
    sg.len = byteLen;
    rc = nvme_rw_sg_sync(&e->Dev, e->BounceIsWrite ? 1 : 0,
                         e->BounceLba + (ULONGLONG)e->BounceDoneBlocks,
                         chunk, &sg, 1u);
    if (rc != NVME_OK) {
        NvmeFinishBounce(HwDeviceExtension, e, rc);
        return;
    }

    if (!e->BounceIsWrite) {
        ScsiPortMoveMemory((PUCHAR)srb->DataBuffer + byteOff, e->Dev.scratch_va, byteLen);
    }

    e->BounceDoneBlocks += chunk;
    if (e->BounceDoneBlocks < e->BounceTotalBlocks) {
        ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NvmeBounceTimer, NVME_BOUNCE_TICK_US);
    } else {
        NvmeFinishBounce(HwDeviceExtension, e, NVME_OK);
    }
}

static BOOLEAN NTAPI HwInterrupt(PVOID HwDeviceExtension) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    if (e->BounceMode) {
        return FALSE;
    }
    if (NvmeDrainCompletions(HwDeviceExtension, e)) {
        NvmeSignalNext(HwDeviceExtension, e);
        return TRUE;
    }
    return FALSE;
}

static VOID NTAPI NvmeWatchdog(PVOID HwDeviceExtension) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    ULONG i;
    BOOLEAN timedOut = FALSE;

    e->WatchdogArmed = FALSE;
    if (e->BounceMode || e->InFlightCount == 0u) {
        return;
    }

    /* First check if any completions arrived without an interrupt */
    if (NvmeDrainCompletions(HwDeviceExtension, e)) {
        NvmeSignalNext(HwDeviceExtension, e);
    }
    if (e->InFlightCount == 0u) {
        return;
    }

    for (i = 0u; i < e->MaxSlots; i++) {
        if (e->SlotSrb[i] != NULL) {
            e->SlotTicks[i]++;
            if (e->SlotTicks[i] >= NVME_WD_MAX_TICKS) {
                timedOut = TRUE;
                break;
            }
        }
    }

    if (timedOut) {
        PSCSI_REQUEST_BLOCK stuck[NVME_PORT_SLOTS];
        ULONG nStuck = 0u;
        for (i = 0u; i < e->MaxSlots; i++) {
            if (e->SlotSrb[i] != NULL) {
                stuck[nStuck++] = e->SlotSrb[i];
                e->SlotSrb[i] = NULL;
                e->SlotTicks[i] = 0u;
                e->SlotUntagged[i] = FALSE;
            }
        }
        e->InFlightCount = 0u;
        e->UntaggedActive = FALSE;
        e->DrainForBarrier = FALSE;
        (void)nvme_init(&e->Dev, 1);
        for (i = 0u; i < nStuck; i++) {
            NvmeSetSense(e, SENSE_HARDWARE_ERROR, ASC_NO_ASC, 0u);
            NvmeCompleteSrbOnly(HwDeviceExtension, e, stuck[i], SRB_STATUS_TIMEOUT);
        }
        NvmeSignalNext(HwDeviceExtension, e);
        return;
    }

    NvmeEnsureWatchdog(HwDeviceExtension, e);
}

static ULONG NTAPI HwFindAdapter(
    PVOID HwDeviceExtension,
    PVOID Context,
    PVOID BusInformation,
    PCHAR ArgumentString,
    PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    PBOOLEAN Again)
{
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    PACCESS_RANGE range = NULL;
    PVOID uncached;
    UCHAR pciCfg[16];
    ULONG i;

    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;
    if (ConfigInfo->NumberOfAccessRanges == 0) {
        return SP_RETURN_NOT_FOUND;
    }

    /* Validate PCI Class 0x01 / SubClass 0x08 / ProgIf 0x02 (NVMe) */
    for (i = 0u; i < sizeof(pciCfg); i++) pciCfg[i] = 0u;
    if (ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration,
                           ConfigInfo->SystemIoBusNumber, ConfigInfo->SlotNumber,
                           pciCfg, sizeof(pciCfg)) == sizeof(pciCfg)) {
        USHORT vid = (USHORT)pciCfg[0] | ((USHORT)pciCfg[1] << 8);
        UCHAR progif = pciCfg[9];
        UCHAR subcls = pciCfg[10];
        UCHAR cls    = pciCfg[11];

        if (vid == 0xFFFFu || cls != 0x01u || subcls != 0x08u || progif != 0x02u) {
            return SP_RETURN_NOT_FOUND;
        }
    }

    /* Explicitly disable MSI/MSI-X and enable Bus Master + Memory + INTx on all OSes */
    e->BusNumber = ConfigInfo->SystemIoBusNumber;
    e->SlotNumber = ConfigInfo->SlotNumber;
    NvmeDisableMsiAndEnableIntx(HwDeviceExtension, e->BusNumber, e->SlotNumber);

    /* Locate first memory BAR (BAR0) */
    for (i = 0u; i < ConfigInfo->NumberOfAccessRanges; i++) {
        PACCESS_RANGE r = &((*ConfigInfo->AccessRanges)[i]);
        if (r->RangeInMemory && r->RangeLength >= 0x2000u) {
            range = r;
            break;
        }
    }
    if (!range) {
        range = &((*ConfigInfo->AccessRanges)[0]);
    }
    if (!range->RangeInMemory) {
        return SP_RETURN_NOT_FOUND;
    }

#ifndef _WIN64
    if (range->RangeStart.HighPart != 0) {
        return SP_RETURN_ERROR;
    }
#endif

    e->MmioBase = (PUCHAR)ScsiPortGetDeviceBase(
        HwDeviceExtension,
        ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber,
        range->RangeStart,
        range->RangeLength,
        FALSE);
    if (!e->MmioBase) {
        return SP_RETURN_ERROR;
    }

#ifndef WIN2K
    if (range->RangeStart.HighPart == 0 &&
        (ULONG_PTR)e->MmioBase == (ULONG_PTR)range->RangeStart.LowPart &&
        range->RangeStart.LowPart >= 0x00100000u) {
        ULONG mapLen = (range->RangeLength < 0x4000u) ? 0x4000u : range->RangeLength;
        PUCHAR mapped = (PUCHAR)NvmeMapPhysLinear(e, range->RangeStart.LowPart, mapLen);
        if (!mapped) return SP_RETURN_ERROR;
        e->MmioBase = mapped;
    }
#endif

    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = 1;
    if (ConfigInfo->Length >=
        FIELD_OFFSET(PORT_CONFIGURATION_INFORMATION, MaximumNumberOfLogicalUnits) + sizeof(UCHAR)) {
        ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    }
    ConfigInfo->MaximumTransferLength = NVME_MAX_TRANSFER_LEN;
    ConfigInfo->NumberOfPhysicalBreaks = NVME_MAX_PHYS_BREAKS;
    ConfigInfo->Master = TRUE;
    ConfigInfo->Dma32BitAddresses = TRUE;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->NeedPhysicalAddresses = TRUE;
    ConfigInfo->MapBuffers = TRUE;
    ConfigInfo->CachesData = TRUE;
    ConfigInfo->AlignmentMask = 0x3u; /* NVMe PRP1 requires DWORD alignment */

#ifdef WIN2K
    ConfigInfo->TaggedQueuing = TRUE;
    ConfigInfo->MultipleRequestPerLu = TRUE;
    if (ConfigInfo->Length >=
        FIELD_OFFSET(PORT_CONFIGURATION_INFORMATION, Dma64BitAddresses) + sizeof(UCHAR)) {
        if (ConfigInfo->Dma64BitAddresses & SCSI_DMA64_SYSTEM_SUPPORTED) {
            ConfigInfo->Dma64BitAddresses = SCSI_DMA64_MINIPORT_SUPPORTED;
        }
    }
#endif

    nvme_setup(&e->Dev, e->MmioBase);
    NvmeClearAllSlots(e);
    e->MaxSlots = NVME_PORT_SLOTS;
    NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);

    uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, NVME_DMA_UNCACHED_BYTES);
    if (!uncached) {
        return SP_RETURN_ERROR;
    }
    {
        ULONG_PTR rawAddr = (ULONG_PTR)uncached;
        ULONG_PTR alignedAddr = (rawAddr + (NVME_PAGE_SIZE - 1u)) & ~(ULONG_PTR)(NVME_PAGE_SIZE - 1u);
        ULONG physLen = 0u;
        SCSI_PHYSICAL_ADDRESS pa = ScsiPortGetPhysicalAddress(
            HwDeviceExtension, NULL, (PVOID)alignedAddr, &physLen);
        uint64_t phys64 = ((uint64_t)(ULONG)pa.HighPart << 32) | (uint64_t)(ULONG)pa.LowPart;
        if (phys64 == 0u || physLen < NVME_DMA_BYTES) {
            return SP_RETURN_ERROR;
        }
        nvme_attach_dma(&e->Dev, (PVOID)alignedAddr, phys64);
    }

    return SP_RETURN_FOUND;
}

static BOOLEAN NTAPI HwInitialize(PVOID HwDeviceExtension) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    NvmeClearAllSlots(e);
    if (nvme_init(&e->Dev, 1) != NVME_OK) {
        return FALSE;
    }
    {
        ULONG hwSlots = (e->Dev.io_depth > 1u) ? (ULONG)(e->Dev.io_depth - 1u) : 1u;
        e->MaxSlots = (hwSlots < NVME_PORT_SLOTS) ? hwSlots : NVME_PORT_SLOTS;
    }
    return TRUE;
}

static BOOLEAN NTAPI HwResetBus(PVOID HwDeviceExtension, ULONG PathId) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    NvmeClearAllSlots(e);
    (void)nvme_init(&e->Dev, 1);
    ScsiPortCompleteRequest(HwDeviceExtension, (UCHAR)PathId, SP_UNTAGGED, SP_UNTAGGED, SRB_STATUS_BUS_RESET);
    NvmeSignalNext(HwDeviceExtension, e);
    return TRUE;
}

static BOOLEAN NvmeHandleReadWrite(
    PVOID HwDeviceExtension,
    PNVME_DEV_EXT e,
    PSCSI_REQUEST_BLOCK Srb,
    BOOLEAN isWrite,
    ULONGLONG lba,
    ULONG blocks)
{
    ULONG totalBytes;
    ULONG sgCount = 0u;
    LONG slot;

    if (blocks == 0u) {
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
        return TRUE;
    }
    if (!e->Dev.ready) {
        NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
        return TRUE;
    }
    if (lba >= e->Dev.total_blocks || (ULONGLONG)blocks > e->Dev.total_blocks - lba) {
        NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0u);
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
        return TRUE;
    }

    if (blocks > 65536u || ((ULONGLONG)blocks << e->Dev.lba_shift) > (ULONGLONG)Srb->DataTransferLength) {
        NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_DATA_OVERRUN);
        return TRUE;
    }
    totalBytes = blocks << e->Dev.lba_shift;

    if (!NvmeIsTaggedSrb(Srb) && e->UntaggedActive) {
        Srb->SrbStatus = SRB_STATUS_BUSY;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        return TRUE;
    }

    slot = NvmeAllocSlot(e);
    if (slot < 0) {
        Srb->SrbStatus = SRB_STATUS_BUSY;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        return TRUE;
    }

    if (NvmeBuildSgList(HwDeviceExtension, Srb, totalBytes, e->SgBuf,
                        NVME_MAX_PHYS_BREAKS + 4u, &sgCount)) {
        int rc = nvme_submit_io_slot(&e->Dev, (uint16_t)slot, isWrite ? 1 : 0,
                                     lba, blocks, e->SgBuf, sgCount);
        if (rc == NVME_OK) {
            e->SlotSrb[slot] = Srb;
            e->SlotTicks[slot] = 0u;
            if (!NvmeIsTaggedSrb(Srb)) {
                e->SlotUntagged[slot] = TRUE;
                e->UntaggedActive = TRUE;
            } else {
                e->SlotUntagged[slot] = FALSE;
            }
            e->InFlightCount++;
            NvmeEnsureWatchdog(HwDeviceExtension, e);
            NvmeSignalNext(HwDeviceExtension, e);
            return TRUE;
        }
        if (rc != NVME_ERR_UNALIGNED) {
            NvmeSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
            NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
            return TRUE;
        }
    }

    /* Rare fallback: 4 KiB bounce-buffer transfer via scratch page.
     * Require all tagged slots to drain first so scratch_va & ordering stay exclusive. */
    if (e->InFlightCount > 0u) {
        e->DrainForBarrier = TRUE;
        Srb->SrbStatus = SRB_STATUS_BUSY;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        return TRUE;
    }

    e->BounceSrb = Srb;
    e->BounceMode = TRUE;
    e->BounceIsWrite = isWrite;
    e->BounceLba = lba;
    e->BounceTotalBlocks = blocks;
    e->BounceDoneBlocks = 0u;
    e->WatchdogArmed = FALSE; /* RequestTimerCall replaces any pending NvmeWatchdog */
    ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NvmeBounceTimer, NVME_BOUNCE_TICK_US);
    return TRUE;
}

static BOOLEAN NTAPI HwStartIo(PVOID HwDeviceExtension, PSCSI_REQUEST_BLOCK Srb) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    UCHAR status = SRB_STATUS_SUCCESS;

    if (Srb->Function == SRB_FUNCTION_RESET_BUS) {
        PSCSI_REQUEST_BLOCK aborted[NVME_PORT_SLOTS + 1u];
        ULONG nAborted = 0u, i;
        for (i = 0u; i < e->MaxSlots; i++) {
            if (e->SlotSrb[i] != NULL && e->SlotSrb[i] != Srb) {
                aborted[nAborted++] = e->SlotSrb[i];
            }
        }
        if (e->BounceSrb != NULL && e->BounceSrb != Srb) {
            aborted[nAborted++] = e->BounceSrb;
        }
        NvmeClearAllSlots(e);
        (void)nvme_init(&e->Dev, 1);
        for (i = 0u; i < nAborted; i++) {
            aborted[i]->SrbStatus = SRB_STATUS_BUS_RESET;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, aborted[i]);
        }
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        NvmeSignalNext(HwDeviceExtension, e);
        return TRUE;
    }

    if (Srb->Function == SRB_FUNCTION_ABORT_COMMAND) {
        Srb->SrbStatus = SRB_STATUS_ABORT_FAILED;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        NvmeSignalNext(HwDeviceExtension, e);
        return TRUE;
    }

    if (e->BounceMode) {
        Srb->SrbStatus = SRB_STATUS_BUSY;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        return TRUE;
    }

    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI) {
        if (Srb->Function == SRB_FUNCTION_FLUSH || Srb->Function == SRB_FUNCTION_SHUTDOWN) {
            NvmeWaitInFlight(HwDeviceExtension, e);
            if (e->Dev.ready && e->InFlightCount == 0u) {
                (void)nvme_flush_sync(&e->Dev);
            }
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else if (Srb->Function == SRB_FUNCTION_RESET_DEVICE ||
                   Srb->Function == SRB_FUNCTION_RESET_LOGICAL_UNIT) {
            NvmeWaitInFlight(HwDeviceExtension, e);
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else {
            Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        }
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        NvmeSignalNext(HwDeviceExtension, e);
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
        UCHAR inq[36];
        ULONG i, n;
        if (!e->Dev.ready) {
            Srb->SrbStatus = SRB_STATUS_SELECTION_TIMEOUT;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
            NvmeSignalNext(HwDeviceExtension, e);
            return TRUE;
        }
        if ((Srb->Cdb[1] & 0x03u) != 0u) {
            NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_CDB_FIELD, 0u);
            NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
            return TRUE;
        }
        for (i = 0u; i < 36u; i++) inq[i] = ' ';
        inq[0] = 0x00u; inq[1] = 0x00u; inq[2] = 0x04u; inq[3] = 0x02u;
        inq[4] = 31u;   inq[5] = 0x00u; inq[6] = 0x00u;
#ifdef WIN2K
        inq[7] = 0x02u; /* CmdQue=1: enable SCSI tagged queuing in disk.sys/scsiport.sys */
#else
        inq[7] = 0x00u;
#endif
        inq[8] = 'N'; inq[9] = 'V'; inq[10] = 'M'; inq[11] = 'e';
        for (i = 0u; i < 16u && e->Dev.model[i] != '\0'; i++) {
            inq[16u + i] = (UCHAR)e->Dev.model[i];
        }
        for (i = 0u; i < 4u && e->Dev.firmware[i] != '\0'; i++) {
            inq[32u + i] = (UCHAR)e->Dev.firmware[i];
        }
        n = (Srb->DataTransferLength < 36u) ? Srb->DataTransferLength : 36u;
        if (Srb->DataBuffer && n > 0u) {
            ScsiPortMoveMemory(Srb->DataBuffer, inq, n);
        }
        Srb->DataTransferLength = n;
        break;
    }

    case SCSIOP_TEST_UNIT_READY:
        if (!e->Dev.ready) {
            NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
            status = SRB_STATUS_ERROR;
        }
        break;

    case SCSIOP_READ_CAPACITY: {
        UCHAR cap[8];
        ULONG lastLba = (e->Dev.total_blocks > 0xFFFFFFFFULL)
                        ? 0xFFFFFFFFu
                        : (e->Dev.total_blocks > 0ULL ? (ULONG)(e->Dev.total_blocks - 1ULL) : 0u);
        ULONG blkSz = e->Dev.block_size;
        if (!e->Dev.ready) {
            NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
            status = SRB_STATUS_ERROR;
            break;
        }
        cap[0] = (UCHAR)(lastLba >> 24);
        cap[1] = (UCHAR)(lastLba >> 16);
        cap[2] = (UCHAR)(lastLba >> 8);
        cap[3] = (UCHAR)(lastLba);
        cap[4] = (UCHAR)(blkSz >> 24);
        cap[5] = (UCHAR)(blkSz >> 16);
        cap[6] = (UCHAR)(blkSz >> 8);
        cap[7] = (UCHAR)(blkSz);
        if (Srb->DataBuffer && Srb->DataTransferLength >= 8u) {
            ScsiPortMoveMemory(Srb->DataBuffer, cap, 8u);
            Srb->DataTransferLength = 8u;
        }
        break;
    }

    case SCSIOP_READ_CAPACITY16: {
        UCHAR cap16[32];
        ULONGLONG lastLba = (e->Dev.total_blocks > 0ULL) ? (e->Dev.total_blocks - 1ULL) : 0ULL;
        ULONG blkSz = e->Dev.block_size;
        ULONG i, n;
        if ((Srb->Cdb[1] & 0x1Fu) != 0x10u) {
            NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_CDB_FIELD, 0u);
            status = SRB_STATUS_ERROR;
            break;
        }
        for (i = 0u; i < 32u; i++) cap16[i] = 0u;
        cap16[0]  = (UCHAR)(lastLba >> 56);
        cap16[1]  = (UCHAR)(lastLba >> 48);
        cap16[2]  = (UCHAR)(lastLba >> 40);
        cap16[3]  = (UCHAR)(lastLba >> 32);
        cap16[4]  = (UCHAR)(lastLba >> 24);
        cap16[5]  = (UCHAR)(lastLba >> 16);
        cap16[6]  = (UCHAR)(lastLba >> 8);
        cap16[7]  = (UCHAR)(lastLba);
        cap16[8]  = (UCHAR)(blkSz >> 24);
        cap16[9]  = (UCHAR)(blkSz >> 16);
        cap16[10] = (UCHAR)(blkSz >> 8);
        cap16[11] = (UCHAR)(blkSz);
        n = (Srb->DataTransferLength < 32u) ? Srb->DataTransferLength : 32u;
        if (Srb->DataBuffer && n > 0u) {
            ScsiPortMoveMemory(Srb->DataBuffer, cap16, n);
        }
        Srb->DataTransferLength = n;
        break;
    }

    case SCSIOP_MODE_SENSE: {
        UCHAR ms[4] = { 3, 0, 0, 0 };
        ULONG n = (Srb->DataTransferLength < 4u) ? Srb->DataTransferLength : 4u;
        if (Srb->DataBuffer && n > 0u) {
            ScsiPortMoveMemory(Srb->DataBuffer, ms, n);
        }
        Srb->DataTransferLength = n;
        break;
    }

    case SCSIOP_MODE_SENSE10: {
        UCHAR ms10[8] = { 0, 6, 0, 0, 0, 0, 0, 0 };
        ULONG n = (Srb->DataTransferLength < 8u) ? Srb->DataTransferLength : 8u;
        if (Srb->DataBuffer && n > 0u) {
            ScsiPortMoveMemory(Srb->DataBuffer, ms10, n);
        }
        Srb->DataTransferLength = n;
        break;
    }

    case SCSIOP_SYNCHRONIZE_CACHE: {
        LONG slot;
        if (!e->Dev.ready) break;
        /* Drain prior in-flight writes first so NVMe FLUSH acts as a strict barrier
         * and keep UntaggedActive set until flush completes (scsiport untagged contract). */
        if (e->InFlightCount > 0u || e->UntaggedActive) {
            if (e->InFlightCount > 0u) {
                e->DrainForBarrier = TRUE;
            }
            Srb->SrbStatus = SRB_STATUS_BUSY;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
            return TRUE;
        }
        slot = NvmeAllocSlot(e);
        if (slot < 0) {
            Srb->SrbStatus = SRB_STATUS_BUSY;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
            return TRUE;
        }
        if (nvme_submit_flush_slot(&e->Dev, (uint16_t)slot) == NVME_OK) {
            e->SlotSrb[slot] = Srb;
            e->SlotTicks[slot] = 0u;
            e->SlotUntagged[slot] = TRUE;
            e->UntaggedActive = TRUE;
            e->InFlightCount++;
            NvmeEnsureWatchdog(HwDeviceExtension, e);
            ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
            return TRUE;
        }
        NvmeSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
        status = SRB_STATUS_ERROR;
        break;
    }

    case SCSIOP_VERIFY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_MEDIUM_REMOVAL:
        break;

    case SCSIOP_READ:
    case SCSIOP_WRITE: {
        ULONGLONG lba = ((ULONGLONG)Srb->Cdb[2] << 24) | ((ULONGLONG)Srb->Cdb[3] << 16) |
                        ((ULONGLONG)Srb->Cdb[4] << 8)  | ((ULONGLONG)Srb->Cdb[5]);
        ULONG blocks = ((ULONG)Srb->Cdb[7] << 8) | (ULONG)Srb->Cdb[8];
        return NvmeHandleReadWrite(HwDeviceExtension, e, Srb,
                                   (Srb->Cdb[0] == SCSIOP_WRITE) ? TRUE : FALSE, lba, blocks);
    }

    case SCSIOP_READ16:
    case SCSIOP_WRITE16: {
        ULONGLONG lba = ((ULONGLONG)Srb->Cdb[2] << 56) | ((ULONGLONG)Srb->Cdb[3] << 48) |
                        ((ULONGLONG)Srb->Cdb[4] << 40) | ((ULONGLONG)Srb->Cdb[5] << 32) |
                        ((ULONGLONG)Srb->Cdb[6] << 24) | ((ULONGLONG)Srb->Cdb[7] << 16) |
                        ((ULONGLONG)Srb->Cdb[8] << 8)  | ((ULONGLONG)Srb->Cdb[9]);
        ULONG blocks = ((ULONG)Srb->Cdb[10] << 24) | ((ULONG)Srb->Cdb[11] << 16) |
                       ((ULONG)Srb->Cdb[12] << 8)  | ((ULONG)Srb->Cdb[13]);
        return NvmeHandleReadWrite(HwDeviceExtension, e, Srb,
                                   (Srb->Cdb[0] == SCSIOP_WRITE16) ? TRUE : FALSE, lba, blocks);
    }

    default:
        status = SRB_STATUS_INVALID_REQUEST;
        NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        break;
    }

    NvmeCompleteSrb(HwDeviceExtension, Srb, status);
    return TRUE;
}

#ifdef WIN2K
static SCSI_ADAPTER_CONTROL_STATUS NTAPI NvmeAdapterControl(
    PVOID HwDeviceExtension,
    SCSI_ADAPTER_CONTROL_TYPE ControlType,
    PVOID Parameters)
{
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;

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
        NvmeWaitInFlight(HwDeviceExtension, e);
        if (e->Dev.ready) {
            if (e->InFlightCount == 0u) {
                (void)nvme_flush_sync(&e->Dev);
            }
            nvme_shutdown(&e->Dev);
        }
        NvmeClearAllSlots(e);
        return ScsiAdapterControlSuccess;
    case ScsiRestartAdapter:
        NvmeDisableMsiAndEnableIntx(HwDeviceExtension, e->BusNumber, e->SlotNumber);
        NvmeClearAllSlots(e);
        if (nvme_init(&e->Dev, 1) == NVME_OK) {
            ULONG hwSlots = (e->Dev.io_depth > 1u) ? (ULONG)(e->Dev.io_depth - 1u) : 1u;
            e->MaxSlots = (hwSlots < NVME_PORT_SLOTS) ? hwSlots : NVME_PORT_SLOTS;
            return ScsiAdapterControlSuccess;
        }
        return ScsiAdapterControlUnsuccessful;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}
#endif

ULONG NTAPI DriverEntry(PVOID DriverObject, PVOID RegistryPath) {
    HW_INITIALIZATION_DATA hwInit;
    ULONG i;
    PUCHAR p = (PUCHAR)&hwInit;

    for (i = 0u; i < sizeof(hwInit); i++) p[i] = 0;

#ifdef WIN2K
    hwInit.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    hwInit.HwAdapterControl = NvmeAdapterControl;
    hwInit.TaggedQueuing = TRUE;
    hwInit.MultipleRequestPerLu = TRUE;
#else
    hwInit.HwInitializationDataSize = FIELD_OFFSET(HW_INITIALIZATION_DATA, HwAdapterControl);
#endif
    hwInit.AdapterInterfaceType = PCIBus;
    hwInit.HwInitialize = HwInitialize;
    hwInit.HwStartIo = HwStartIo;
    hwInit.HwInterrupt = HwInterrupt;
    hwInit.HwFindAdapter = HwFindAdapter;
    hwInit.HwResetBus = HwResetBus;
    hwInit.DeviceExtensionSize = sizeof(NVME_DEV_EXT);
    hwInit.NumberOfAccessRanges = 1;
    hwInit.MapBuffers = TRUE;
    hwInit.NeedPhysicalAddresses = TRUE;
    hwInit.AutoRequestSense = TRUE;
    hwInit.VendorIdLength = 0;
    hwInit.DeviceIdLength = 0;

    return ScsiPortInitialize(DriverObject, RegistryPath, &hwInit, NULL);
}
