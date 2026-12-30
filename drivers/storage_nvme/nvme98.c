/*
 * nvme98.c - Windows 98 / 98SE / Win2k / XP / XP x64 SCSI Miniport Driver for NVMe
 * Hardware: PCI\VEN_8086&DEV_F1A5 (Intel SSD 600p) and generic PCI\CC_010802
 *
 * Deployed as \WINDOWS\SYSTEM\IOSUBSYS\nvme98.mpd (Win98) or
 * \WINNT\SYSTEM32\DRIVERS\nvme2k.sys (Win2k / XP / XP x64, Start=0 boot-capable).
 * Imports ONLY scsiport.sys.
 *
 * Design:
 *   - Strictly ordered QD=1 across all OSes (zero out-of-order write hazards,
 *     zero scsiport tagged-queuing / SRB_STATUS_BUSY retry-exhaustion pitfalls)
 *   - 32-bit DMA via scsiport/HAL map registers (Dma32BitAddresses = TRUE)
 *   - Per-page 4 KiB uncached DMA attachment (Win98 SCSIPORT.PDR clamps
 *     ScsiPortGetPhysicalAddress() to 4096 B per page)
 *   - Win2k / XP / XP x64: interrupt-driven zero-copy PRP1/PRP2 + 4 KiB PRP list
 *     page (64 KiB max SRB, <= 16 breaks), MDTS-aware 4 KiB bounce fallback
 *   - Win98 / 98SE: pure synchronous polled 4 KiB bounce I/O (INTx masked) using
 *     ScsiPortRead/WriteRegisterBufferUchar for IORF_SCATTER_GATHER compatibility
 */
#if !defined(_AMD64_) && !defined(_X86_)
#define _X86_ 1
#endif

#include <ntdef.h>
#include <miniport.h>
#include <srb.h>
#include <scsi.h>

#include "nvme_core.h"

#if defined(WIN2K) && !defined(_WIN64)
#define NVME_MAX_TRANSFER_LEN       524288u /* 512 KiB per SRB on 32-bit NT4/2k/XP (<= 129 PRP entries) */
#define NVME_MAX_PHYS_BREAKS        128u    /* <= 129 SG pages -> fits easily in 512-entry PRP page */
#elif defined(_WIN64)
#define NVME_MAX_TRANSFER_LEN       131072u /* 128 KiB per SRB on XP x64 (>4 GiB HAL map-register pool) */
#define NVME_MAX_PHYS_BREAKS        33u
#else
#define NVME_MAX_TRANSFER_LEN       65536u  /* 64 KiB per SRB on Win98 IOS */
#define NVME_MAX_PHYS_BREAKS        16u
#endif

#ifdef WIN2K
#define NVME_MINIPORT_DMA_PAGES     6u      /* ASQ, ACQ, IOSQ, IOCQ, Scratch, PRP List (24 KiB) */
#define NVME_DMA_UNCACHED_BYTES     ((NVME_MINIPORT_DMA_PAGES + 1u) * NVME_PAGE_SIZE)
#define NVME_DMA_UNCACHED_EXACT     (NVME_MINIPORT_DMA_PAGES * NVME_PAGE_SIZE)
#else
#define NVME_WIN98_FAST_BOUNCE_PGS  8u      /* 32 KiB multi-page bounce window (< 64 KiB VMM/DMA limit) */
#define NVME_MINIPORT_DMA_PAGES     (5u + NVME_WIN98_FAST_BOUNCE_PGS) /* 52 KiB (ASQ, ACQ, IOSQ, IOCQ, PRP, 8x4K) */
#define NVME_MINIPORT_MIN_PAGES     6u      /* 24 KiB low-memory fallback (dedicated 4K PRP + 4K bounce) */
#define NVME_DMA_UNCACHED_BYTES     ((NVME_MINIPORT_DMA_PAGES + 1u) * NVME_PAGE_SIZE) /* 56 KiB (< 64 KiB) */
#define NVME_DMA_UNCACHED_MIN_BYTES ((NVME_MINIPORT_MIN_PAGES + 1u) * NVME_PAGE_SIZE)
#define NVME_DMA_UNCACHED_EXACT     (NVME_MINIPORT_MIN_PAGES * NVME_PAGE_SIZE)
#endif

#ifdef WIN2K
#define NVME_WD_PERIOD_US           20000u  /* 20 ms watchdog poll */
#define NVME_WD_MAX_TICKS           250u    /* 5 s timeout */
#endif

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
    BOOLEAN             WasShutdown;

#ifdef WIN2K
    PSCSI_REQUEST_BLOCK ActiveSrb;
    ULONG               WdTicks;

    /* Chunked zero-copy SG DMA (when SRB > MDTS) or 4 KiB bounce fallback (unaligned) */
    BOOLEAN             BounceMode;
    BOOLEAN             ChunkSgMode;
    BOOLEAN             BounceIsWrite;
    ULONGLONG           BounceLba;
    ULONG               BounceTotalBlocks;
    ULONG               BounceDoneBlocks;
    ULONG               BounceChunkBlocks;
    ULONG               SgTotalCount;
    ULONG               SgCurIdx;
    ULONG               SgCurOff;
    nvme_sg_entry_t     SgBuf[NVME_MAX_PHYS_BREAKS + 4u];
    nvme_sg_entry_t     SgSlice[NVME_MAX_PHYS_BREAKS + 4u];
#endif

    UCHAR               LastSenseKey;
    UCHAR               LastAsc;
    UCHAR               LastAscq;

#ifdef WIN2K
    ULONG               BusNumber;
    ULONG               SlotNumber;
#else
    ULONG               Win98BouncePages;
    nvme_sg_entry_t     Win98BounceSg[NVME_WIN98_FAST_BOUNCE_PGS];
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

static VOID NvmeCompleteSrb(PVOID HwDeviceExtension, PSCSI_REQUEST_BLOCK Srb, UCHAR SrbStatus) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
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
    ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
}

static VOID NvmeConfigurePciAndDisableMsi(PVOID HwDeviceExtension, ULONG bus, ULONG slot) {
    UCHAR cfg[256];
    ULONG len, k, hops;
    USHORT pciCmd, pciSts, wantCmd;
    UCHAR capPtr;

    for (k = 0u; k < sizeof(cfg); k++) cfg[k] = 0u;
    len = ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration, bus, slot, cfg, sizeof(cfg));
    if (len < 0x38u) {
        /* Fallback for ports that clamp PCI config reads to header bytes */
        USHORT pciHdr[4] = { 0, 0, 0, 0 };
        if (ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration, bus, slot,
                               pciHdr, sizeof(pciHdr)) == sizeof(pciHdr)) {
#ifdef WIN2K
            wantCmd = (USHORT)((pciHdr[2] | 0x0006u) & (USHORT)~0x0400u);
#else
            wantCmd = (USHORT)(pciHdr[2] | 0x0406u); /* Bus Master + Memory + INTx Disable */
#endif
            if (wantCmd != pciHdr[2]) {
                ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                           bus, slot, &wantCmd, 4u, sizeof(wantCmd));
            }
        }
        return;
    }

    pciCmd = (USHORT)cfg[4] | ((USHORT)cfg[5] << 8);
    pciSts = (USHORT)cfg[6] | ((USHORT)cfg[7] << 8);
#ifdef WIN2K
    wantCmd = (USHORT)((pciCmd | 0x0006u) & (USHORT)~0x0400u);
#else
    wantCmd = (USHORT)(pciCmd | 0x0406u); /* Bus Master + Memory + INTx Disable */
#endif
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

#ifdef WIN2K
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
#endif

#ifdef WIN2K
static VOID NvmeFinishActive(PVOID HwDeviceExtension, PNVME_DEV_EXT e, int nvmeStatus) {
    PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;
    e->ActiveSrb = NULL;
    e->BounceMode = FALSE;
    e->ChunkSgMode = FALSE;
    e->WdTicks = 0u;
    if (!srb) return;

    if (nvmeStatus == NVME_OK) {
        NvmeCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_SUCCESS);
    } else if (nvmeStatus == NVME_ERR_TIMEOUT) {
        NvmeSetSense(e, SENSE_HARDWARE_ERROR, ASC_NO_ASC, 0u);
        NvmeCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_TIMEOUT);
    } else {
        NvmeSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
        NvmeCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_ERROR);
    }
}

static VOID NTAPI NvmeWatchdog(PVOID HwDeviceExtension);
static VOID NvmeStartBounceChunk(PVOID HwDeviceExtension, PNVME_DEV_EXT e);

static VOID NvmeStartSgChunk(PVOID HwDeviceExtension, PNVME_DEV_EXT e) {
    PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;
    ULONG maxBlks, rem, chunk, needBytes, sliceCnt = 0u;
    ULONG idx = e->SgCurIdx, off = e->SgCurOff;
    int rc;

    if (!srb || !e->ChunkSgMode || e->BounceDoneBlocks >= e->BounceTotalBlocks) {
        NvmeFinishActive(HwDeviceExtension, e, NVME_ERR_IO);
        return;
    }

    maxBlks = (e->Dev.max_xfer_bytes >> e->Dev.lba_shift);
    if (maxBlks == 0u) maxBlks = 1u;
    rem = e->BounceTotalBlocks - e->BounceDoneBlocks;
    chunk = (rem > maxBlks) ? maxBlks : rem;
    needBytes = chunk << e->Dev.lba_shift;

    while (needBytes > 0u && idx < e->SgTotalCount) {
        ULONG avail = e->SgBuf[idx].len - off;
        ULONG take = (avail > needBytes) ? needBytes : avail;
        if (sliceCnt >= NVME_MAX_PHYS_BREAKS + 4u) {
            idx = e->SgTotalCount;
            break;
        }
        e->SgSlice[sliceCnt].phys_addr = e->SgBuf[idx].phys_addr + (uint64_t)off;
        e->SgSlice[sliceCnt].len = take;
        sliceCnt++;
        needBytes -= take;
        off += take;
        if (off >= e->SgBuf[idx].len) {
            idx++;
            off = 0u;
        }
    }

    if (needBytes == 0u && sliceCnt > 0u) {
        e->SgCurIdx = idx;
        e->SgCurOff = off;
        e->BounceChunkBlocks = chunk;
        e->WdTicks = 0u;
        rc = nvme_start_io_sg(&e->Dev, e->BounceIsWrite ? 1 : 0,
                              e->BounceLba + (ULONGLONG)e->BounceDoneBlocks,
                              chunk, e->SgSlice, sliceCnt);
        if (rc == NVME_OK) {
            if (e->ActiveSrb == srb) {
                ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NvmeWatchdog, NVME_WD_PERIOD_US);
            }
            return;
        }
        if (rc != NVME_ERR_UNALIGNED) {
            NvmeFinishActive(HwDeviceExtension, e, rc);
            return;
        }
    }

    /* Slice had non-4K interior alignment: seamlessly continue remaining blocks via 4K bounce */
    e->ChunkSgMode = FALSE;
    e->BounceMode = TRUE;
    NvmeStartBounceChunk(HwDeviceExtension, e);
}

static VOID NvmeStartBounceChunk(PVOID HwDeviceExtension, PNVME_DEV_EXT e) {
    PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;
    ULONG blkPerPage, rem, chunk;
    ULONG byteOff, byteLen;
    nvme_sg_entry_t sg;
    int rc;

    if (!srb || !e->BounceMode || !srb->DataBuffer || e->BounceDoneBlocks >= e->BounceTotalBlocks) {
        NvmeFinishActive(HwDeviceExtension, e, NVME_ERR_IO);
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

    e->BounceChunkBlocks = chunk;
    e->WdTicks = 0u;
    sg.phys_addr = e->Dev.scratch_phys;
    sg.len = byteLen;
    rc = nvme_start_io_sg(&e->Dev, e->BounceIsWrite ? 1 : 0,
                          e->BounceLba + (ULONGLONG)e->BounceDoneBlocks,
                          chunk, &sg, 1u);
    if (rc != NVME_OK) {
        NvmeFinishActive(HwDeviceExtension, e, rc);
        return;
    }
    if (e->ActiveSrb == srb) {
        ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NvmeWatchdog, NVME_WD_PERIOD_US);
    }
}

static VOID NvmeOnIoComplete(PVOID HwDeviceExtension, PNVME_DEV_EXT e, int nvmeStatus) {
    if (e->ChunkSgMode) {
        if (nvmeStatus != NVME_OK || !e->ActiveSrb) {
            NvmeFinishActive(HwDeviceExtension, e, (nvmeStatus != NVME_OK) ? nvmeStatus : NVME_ERR_IO);
            return;
        }
        e->BounceDoneBlocks += e->BounceChunkBlocks;
        if (e->BounceDoneBlocks < e->BounceTotalBlocks) {
            NvmeStartSgChunk(HwDeviceExtension, e);
        } else {
            NvmeFinishActive(HwDeviceExtension, e, NVME_OK);
        }
        return;
    }
    if (!e->BounceMode) {
        NvmeFinishActive(HwDeviceExtension, e, nvmeStatus);
        return;
    }
    if (nvmeStatus != NVME_OK || !e->ActiveSrb || !e->ActiveSrb->DataBuffer) {
        NvmeFinishActive(HwDeviceExtension, e, (nvmeStatus != NVME_OK) ? nvmeStatus : NVME_ERR_IO);
        return;
    }
    if (!e->BounceIsWrite) {
        ULONG byteOff = e->BounceDoneBlocks << e->Dev.lba_shift;
        ULONG byteLen = e->BounceChunkBlocks << e->Dev.lba_shift;
        ScsiPortMoveMemory((PUCHAR)e->ActiveSrb->DataBuffer + byteOff, e->Dev.scratch_va, byteLen);
    }
    e->BounceDoneBlocks += e->BounceChunkBlocks;
    if (e->BounceDoneBlocks < e->BounceTotalBlocks) {
        NvmeStartBounceChunk(HwDeviceExtension, e);
    } else {
        NvmeFinishActive(HwDeviceExtension, e, NVME_OK);
    }
}
#endif

static BOOLEAN NTAPI HwInterrupt(PVOID HwDeviceExtension) {
#ifndef WIN2K
    /* Win98 runs pure synchronous polled NVMe with INTx masked (avoids shared IRQ 4 hangs) */
    UNREFERENCED_PARAMETER(HwDeviceExtension);
    return FALSE;
#else
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    int done = 0, st = NVME_OK;
    int serviced = nvme_handle_irq(&e->Dev, &done, &st);
    if (done && e->ActiveSrb != NULL) {
        NvmeOnIoComplete(HwDeviceExtension, e, st);
    }
    return serviced ? TRUE : FALSE;
#endif
}

#ifdef WIN2K
static VOID NTAPI NvmeWatchdog(PVOID HwDeviceExtension) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    int done = 0, st = NVME_OK;

    if (e->ActiveSrb == NULL) {
        return;
    }

    /* Check if completion arrived without firing an IRQ */
    (void)nvme_handle_irq(&e->Dev, &done, &st);
    if (done) {
        NvmeOnIoComplete(HwDeviceExtension, e, st);
        return;
    }

    e->WdTicks++;
    if (e->WdTicks >= NVME_WD_MAX_TICKS) {
        PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;
        e->ActiveSrb = NULL;
        e->BounceMode = FALSE;
        e->ChunkSgMode = FALSE;
        e->WdTicks = 0u;
        e->WasShutdown = FALSE;
        (void)nvme_init(&e->Dev, 1);
        NvmeSetSense(e, SENSE_HARDWARE_ERROR, ASC_NO_ASC, 0u);
        NvmeCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_TIMEOUT);
        return;
    }

    ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NvmeWatchdog, NVME_WD_PERIOD_US);
}
#endif

#ifdef WINNT4
typedef struct _NVME_NT4_SCAN {
    ULONG LastBus;
    ULONG NextDevFn;
} NVME_NT4_SCAN;
#endif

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

    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;
    if (ConfigInfo->NumberOfAccessRanges == 0) {
        return SP_RETURN_NOT_FOUND;
    }

#ifdef WINNT4
    {
        NVME_NT4_SCAN *scan = (NVME_NT4_SCAN *)Context;
        ULONG bus = ConfigInfo->SystemIoBusNumber;
        UCHAR fullCfg[64];
        BOOLEAN found = FALSE;
        ULONG devFn;

        if (!scan) {
            return SP_RETURN_NOT_FOUND;
        }
        if (scan->LastBus != bus) {
            scan->LastBus = bus;
            scan->NextDevFn = 0u;
        }
        for (devFn = scan->NextDevFn; devFn < 256u; devFn++) {
            ULONG dev = devFn >> 3;
            ULONG fn  = devFn & 7u;
            ULONG slot = (fn << 5) | dev;
            USHORT vid;

            for (i = 0u; i < sizeof(fullCfg); i++) fullCfg[i] = 0u;
            if (ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration,
                                   bus, slot, fullCfg, sizeof(fullCfg)) != sizeof(fullCfg)) {
                if (fn == 0u) devFn |= 7u;
                continue;
            }
            vid = (USHORT)fullCfg[0] | ((USHORT)fullCfg[1] << 8);
            if (vid == 0xFFFFu || vid == 0x0000u) {
                if (fn == 0u) devFn |= 7u;
                continue;
            }
            if (fullCfg[11] == 0x01u && fullCfg[10] == 0x08u && fullCfg[9] == 0x02u) {
                ULONG rawBar0 = (ULONG)fullCfg[0x10] | ((ULONG)fullCfg[0x11] << 8) |
                                ((ULONG)fullCfg[0x12] << 16) | ((ULONG)fullCfg[0x13] << 24);
                ULONG bar0Hi = 0u;
                ULONG phys0 = rawBar0 & ~0x0Fu;
                if ((rawBar0 & 0x06u) == 0x04u) {
                    bar0Hi = (ULONG)fullCfg[0x14] | ((ULONG)fullCfg[0x15] << 8) |
                             ((ULONG)fullCfg[0x16] << 16) | ((ULONG)fullCfg[0x17] << 24);
                }
                if ((rawBar0 & 0x01u) == 0u && phys0 != 0u && bar0Hi == 0u) {
                    UCHAR irqLine = fullCfg[0x3C];
                    PACCESS_RANGE r0 = &((*ConfigInfo->AccessRanges)[0]);
                    ConfigInfo->SlotNumber = slot;
                    r0->RangeStart.LowPart = phys0;
                    r0->RangeStart.HighPart = 0;
                    r0->RangeLength = 0x4000u;
                    r0->RangeInMemory = TRUE;
                    if (irqLine > 0u && irqLine < 0xFFu) {
                        ConfigInfo->BusInterruptLevel = irqLine;
                        ConfigInfo->InterruptMode = LevelSensitive;
                    }
                    scan->NextDevFn = devFn + 1u;
                    *Again = TRUE;
                    found = TRUE;
                    break;
                }
            }
            if (fn == 0u && (fullCfg[0x0E] & 0x80u) == 0u) {
                devFn |= 7u;
            }
        }
        if (!found) {
            scan->NextDevFn = 256u;
            return SP_RETURN_NOT_FOUND;
        }
    }
#else
    UNREFERENCED_PARAMETER(Context);
#endif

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

    /* Disable MSI/MSI-X, enable Bus Master + Memory (and INTx on Win2k/XP/XP64) */
#ifdef WIN2K
    e->BusNumber = ConfigInfo->SystemIoBusNumber;
    e->SlotNumber = ConfigInfo->SlotNumber;
#endif
    NvmeConfigurePciAndDisableMsi(HwDeviceExtension,
                                  ConfigInfo->SystemIoBusNumber,
                                  ConfigInfo->SlotNumber);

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
#ifdef WIN2K
    ConfigInfo->CachesData = TRUE;
    ConfigInfo->AlignmentMask = 0x3u; /* NVMe PRP1 requires DWORD alignment */
#else
    ConfigInfo->CachesData = FALSE;
    ConfigInfo->AlignmentMask = 0x0u; /* Win98 bounces via 4 KiB-aligned scratch_va */
#endif

    nvme_setup(&e->Dev, e->MmioBase);
    e->WasShutdown = FALSE;
#ifdef WIN2K
    e->ActiveSrb = NULL;
    e->BounceMode = FALSE;
    e->ChunkSgMode = FALSE;
    e->WdTicks = 0u;
#endif
    NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);

#ifdef WIN2K
    uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, NVME_DMA_UNCACHED_BYTES);
    if (!uncached) {
        uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, NVME_DMA_UNCACHED_EXACT);
        if (!uncached || (((ULONG_PTR)uncached) & NVME_PAGE_MASK) != 0u) {
            return SP_RETURN_ERROR;
        }
    }
    {
        ULONG_PTR rawAddr = (ULONG_PTR)uncached;
        ULONG_PTR alignedAddr = (rawAddr + (NVME_PAGE_SIZE - 1u)) & ~(ULONG_PTR)(NVME_PAGE_SIZE - 1u);
        PUCHAR    pageVa[NVME_MINIPORT_DMA_PAGES];
        uint64_t  pagePa[NVME_MINIPORT_DMA_PAGES];
        ULONG     p;

        for (p = 0u; p < NVME_MINIPORT_DMA_PAGES; p++) {
            ULONG physLen = 0u;
            SCSI_PHYSICAL_ADDRESS pa;
            uint64_t phys64;

            pageVa[p] = (PUCHAR)(alignedAddr + (ULONG_PTR)p * NVME_PAGE_SIZE);
            pa = ScsiPortGetPhysicalAddress(HwDeviceExtension, NULL, pageVa[p], &physLen);
            phys64 = ((uint64_t)(ULONG)pa.HighPart << 32) | (uint64_t)(ULONG)pa.LowPart;
            if (phys64 == 0u || physLen < NVME_PAGE_SIZE) {
                return SP_RETURN_ERROR;
            }
            pagePa[p] = phys64;
        }

        nvme_attach_dma_pages(&e->Dev,
                              pageVa[0], pagePa[0],
                              pageVa[1], pagePa[1],
                              pageVa[2], pagePa[2],
                              pageVa[3], pagePa[3],
                              pageVa[4], pagePa[4],
                              pageVa[5], pagePa[5],
                              NVME_PRP_LIST_MAX);
    }
#else
    {
        /*
         * Win98 SE: allocate 5 core pages (ASQ, ACQ, IOSQ, IOCQ, dedicated 4 KiB
         * PRP list page — avoiding non-4K PRP2 / shared-IOCQ quirks on Intel 600p
         * SM2260) + 8 bounce pages (32 KiB window; 56 KiB total request stays
         * strictly under Win98's 64 KiB VMM/VDMAD boundary), falling back to
         * 6 pages (4 KiB single-page bounce) if contiguous pages are tight.
         */
        ULONG totalPages = NVME_MINIPORT_DMA_PAGES;
        uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, NVME_DMA_UNCACHED_BYTES);
        if (!uncached) {
            totalPages = NVME_MINIPORT_MIN_PAGES;
            uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, NVME_DMA_UNCACHED_MIN_BYTES);
            if (!uncached) {
                uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, NVME_DMA_UNCACHED_EXACT);
                if (!uncached || (((ULONG_PTR)uncached) & NVME_PAGE_MASK) != 0u) {
                    return SP_RETURN_ERROR;
                }
            }
        }
        {
            ULONG_PTR rawAddr = (ULONG_PTR)uncached;
            ULONG_PTR alignedAddr = (rawAddr + (NVME_PAGE_SIZE - 1u)) & ~(ULONG_PTR)(NVME_PAGE_SIZE - 1u);
            PUCHAR    pageVa[NVME_MINIPORT_DMA_PAGES];
            uint64_t  pagePa[NVME_MINIPORT_DMA_PAGES];
            ULONG     p;

            for (p = 0u; p < totalPages; p++) {
                ULONG physLen = 0u;
                SCSI_PHYSICAL_ADDRESS pa;
                uint64_t phys64;

                pageVa[p] = (PUCHAR)(alignedAddr + (ULONG_PTR)p * NVME_PAGE_SIZE);
                pa = ScsiPortGetPhysicalAddress(HwDeviceExtension, NULL, pageVa[p], &physLen);
                phys64 = (uint64_t)ScsiPortConvertPhysicalAddressToUlong(pa);
                if (phys64 == 0u || physLen < NVME_PAGE_SIZE) {
                    return SP_RETURN_ERROR;
                }
                pagePa[p] = phys64;
            }

            e->Win98BouncePages = totalPages - 5u;
            for (p = 0u; p < e->Win98BouncePages; p++) {
                e->Win98BounceSg[p].phys_addr = pagePa[5u + p];
                e->Win98BounceSg[p].len = NVME_PAGE_SIZE;
            }

            nvme_attach_dma_pages(&e->Dev,
                                  pageVa[0], pagePa[0],
                                  pageVa[1], pagePa[1],
                                  pageVa[2], pagePa[2],
                                  pageVa[3], pagePa[3],
                                  pageVa[5], pagePa[5],
                                  pageVa[4], pagePa[4],
                                  NVME_PRP_LIST_MAX);
        }
    }
#endif

    return SP_RETURN_FOUND;
}

static VOID NvmeResetControllerState(PVOID HwDeviceExtension, PNVME_DEV_EXT e) {
    e->WasShutdown = FALSE;
#ifdef WIN2K
    ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NULL, 0);
    e->ActiveSrb = NULL;
    e->BounceMode = FALSE;
    e->ChunkSgMode = FALSE;
    e->WdTicks = 0u;
    (void)nvme_init(&e->Dev, 1);
#else
    UNREFERENCED_PARAMETER(HwDeviceExtension);
    (void)nvme_init(&e->Dev, 0);
#endif
}

static VOID NvmeEnsureReadyAfterShutdown(PNVME_DEV_EXT e) {
    if (e->WasShutdown && !e->Dev.ready) {
        e->WasShutdown = FALSE;
#ifdef WIN2K
        (void)nvme_init(&e->Dev, 1);
#else
        (void)nvme_init(&e->Dev, 0);
#endif
    }
}

static BOOLEAN NTAPI HwInitialize(PVOID HwDeviceExtension) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    e->WasShutdown = FALSE;
#ifdef WIN2K
    e->ActiveSrb = NULL;
    e->BounceMode = FALSE;
    e->ChunkSgMode = FALSE;
    e->WdTicks = 0u;
    return (nvme_init(&e->Dev, 1) == NVME_OK) ? TRUE : FALSE;
#else
    /* Win98: mask NVMe INTx (IEN=0, INTMS=~0) and run pure synchronous polled I/O */
    return (nvme_init(&e->Dev, 0) == NVME_OK) ? TRUE : FALSE;
#endif
}

static BOOLEAN NTAPI HwResetBus(PVOID HwDeviceExtension, ULONG PathId) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    NvmeResetControllerState(HwDeviceExtension, e);
    ScsiPortCompleteRequest(HwDeviceExtension, (UCHAR)PathId, SP_UNTAGGED, SP_UNTAGGED, SRB_STATUS_BUS_RESET);
    ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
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
    if (blocks == 0u) {
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
        return TRUE;
    }
    NvmeEnsureReadyAfterShutdown(e);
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

#ifndef WIN2K
    /*
     * Win98 SE: synchronous polled multi-page (up to 64 KiB) bounce I/O via
     * scratch_va + Win98BounceSg[] (PRP1 + PRP2 list).
     * ScsiPortRead/WriteRegisterBufferUchar handle both contiguous and
     * IORF_SCATTER_GATHER IOPs (walking IOP->IOR_buffer_ptr automatically).
     */
    if (!Srb->DataBuffer) {
        NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
        return TRUE;
    }
    {
        ULONG bouncePages = (e->Win98BouncePages > 0u) ? e->Win98BouncePages : 1u;
        ULONG bounceBytes = bouncePages * NVME_PAGE_SIZE;
        ULONG maxBlks;
        ULONG doneBlks = 0u;
        if (e->Dev.max_xfer_bytes > 0u && bounceBytes > e->Dev.max_xfer_bytes) {
            bounceBytes = e->Dev.max_xfer_bytes;
        }
        maxBlks = bounceBytes >> e->Dev.lba_shift;
        if (maxBlks == 0u) maxBlks = 1u;

        while (doneBlks < blocks) {
            ULONG rem = blocks - doneBlks;
            ULONG chunk = (rem > maxBlks) ? maxBlks : rem;
            ULONG byteOff = doneBlks << e->Dev.lba_shift;
            ULONG byteLen = chunk << e->Dev.lba_shift;
            ULONG sgPages = (byteLen + NVME_PAGE_SIZE - 1u) >> 12;
            ULONG lastLen = byteLen & NVME_PAGE_MASK;
            int rc;

            if (sgPages == 0u) sgPages = 1u;
            if (isWrite) {
                ScsiPortWriteRegisterBufferUchar((PUCHAR)e->Dev.scratch_va,
                                                 (PUCHAR)Srb->DataBuffer + byteOff,
                                                 byteLen);
            }
            e->Win98BounceSg[sgPages - 1u].len = (lastLen != 0u) ? lastLen : NVME_PAGE_SIZE;
            rc = nvme_rw_sg_sync(&e->Dev, isWrite ? 1 : 0, lba + (ULONGLONG)doneBlks,
                                 chunk, e->Win98BounceSg, sgPages);
            e->Win98BounceSg[sgPages - 1u].len = NVME_PAGE_SIZE;
            if (rc != NVME_OK) {
                NvmeSetSense(e, (rc == NVME_ERR_TIMEOUT) ? SENSE_HARDWARE_ERROR : SENSE_MEDIUM_ERROR,
                             ASC_NO_ASC, 0u);
                NvmeCompleteSrb(HwDeviceExtension, Srb,
                                (rc == NVME_ERR_TIMEOUT) ? SRB_STATUS_TIMEOUT : SRB_STATUS_ERROR);
                return TRUE;
            }
            if (!isWrite) {
                ScsiPortReadRegisterBufferUchar((PUCHAR)e->Dev.scratch_va,
                                                (PUCHAR)Srb->DataBuffer + byteOff,
                                                byteLen);
            }
            doneBlks += chunk;
        }
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
        return TRUE;
    }
#else
    if (!Srb->DataBuffer) {
        NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_INVALID_REQUEST);
        return TRUE;
    }
    {
        ULONG totalBytes = blocks << e->Dev.lba_shift;
        ULONG sgCount = 0u;

        if (NvmeBuildSgList(HwDeviceExtension, Srb, totalBytes, e->SgBuf,
                            NVME_MAX_PHYS_BREAKS + 4u, &sgCount)) {
            if (e->Dev.max_xfer_bytes > 0u && totalBytes > e->Dev.max_xfer_bytes) {
                /* Drive MDTS < SRB size: split into zero-copy max_xfer_bytes DMA chunks */
                e->ActiveSrb = Srb;
                e->BounceMode = FALSE;
                e->ChunkSgMode = TRUE;
                e->BounceIsWrite = isWrite;
                e->BounceLba = lba;
                e->BounceTotalBlocks = blocks;
                e->BounceDoneBlocks = 0u;
                e->BounceChunkBlocks = 0u;
                e->SgTotalCount = sgCount;
                e->SgCurIdx = 0u;
                e->SgCurOff = 0u;
                NvmeStartSgChunk(HwDeviceExtension, e);
                return TRUE;
            }
            {
                int rc;
                /* Arm ActiveSrb BEFORE ringing the SQ doorbell so an immediate ISR never misses it */
                e->ActiveSrb = Srb;
                e->BounceMode = FALSE;
                e->ChunkSgMode = FALSE;
                e->WdTicks = 0u;
                rc = nvme_start_io_sg(&e->Dev, isWrite ? 1 : 0, lba, blocks, e->SgBuf, sgCount);
                if (rc == NVME_OK) {
                    if (e->ActiveSrb == Srb) {
                        ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NvmeWatchdog, NVME_WD_PERIOD_US);
                    }
                    return TRUE;
                }
                e->ActiveSrb = NULL;
                if (rc != NVME_ERR_UNALIGNED) {
                    NvmeSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
                    NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
                    return TRUE;
                }
            }
        }
    }

    /* Rare fallback: interrupt-driven 4 KiB bounce-buffer transfer via scratch page */
    e->ActiveSrb = Srb;
    e->BounceMode = TRUE;
    e->ChunkSgMode = FALSE;
    e->BounceIsWrite = isWrite;
    e->BounceLba = lba;
    e->BounceTotalBlocks = blocks;
    e->BounceDoneBlocks = 0u;
    e->BounceChunkBlocks = 0u;
    NvmeStartBounceChunk(HwDeviceExtension, e);
    return TRUE;
#endif
}

static BOOLEAN NTAPI HwStartIo(PVOID HwDeviceExtension, PSCSI_REQUEST_BLOCK Srb) {
    PNVME_DEV_EXT e = (PNVME_DEV_EXT)HwDeviceExtension;
    UCHAR status = SRB_STATUS_SUCCESS;

    if (Srb->Function == SRB_FUNCTION_RESET_BUS) {
#ifdef WIN2K
        PSCSI_REQUEST_BLOCK aborted = e->ActiveSrb;
#endif
        NvmeResetControllerState(HwDeviceExtension, e);
#ifdef WIN2K
        if (aborted && aborted != Srb) {
            aborted->SrbStatus = SRB_STATUS_BUS_RESET;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, aborted);
        }
#endif
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
        return TRUE;
    }

    if (Srb->Function == SRB_FUNCTION_ABORT_COMMAND) {
        Srb->SrbStatus = SRB_STATUS_ABORT_FAILED;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
        return TRUE;
    }

#ifdef WIN2K
    if (e->ActiveSrb != NULL) {
        Srb->SrbStatus = SRB_STATUS_BUSY;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        return TRUE;
    }
#endif

    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI) {
        if (Srb->Function == SRB_FUNCTION_FLUSH) {
            NvmeEnsureReadyAfterShutdown(e);
            if (e->Dev.ready) {
#ifdef WIN2K
                /* Mask INTx during synchronous flush so HwInterrupt cannot steal the CQE */
                osal_w32(e->Dev.mmio, NVME_REG_INTMS, 0xFFFFFFFFu);
                (void)osal_r32(e->Dev.mmio, NVME_REG_INTMS);
                (void)nvme_flush_sync(&e->Dev);
                osal_w32(e->Dev.mmio, NVME_REG_INTMC, 1u);
#else
                (void)nvme_flush_sync(&e->Dev);
#endif
            }
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else if (Srb->Function == SRB_FUNCTION_SHUTDOWN) {
            /* Flush volatile write cache and issue NVMe CC.SHN_NORMAL shutdown notification
             * (critical on NT 4.0 and Win98, which have no HwAdapterControl ScsiStopAdapter). */
#ifdef WIN2K
            ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NULL, 0);
#endif
            if (e->Dev.ready) {
                osal_w32(e->Dev.mmio, NVME_REG_INTMS, 0xFFFFFFFFu);
                (void)osal_r32(e->Dev.mmio, NVME_REG_INTMS);
                (void)nvme_flush_sync(&e->Dev);
                nvme_shutdown(&e->Dev);
                e->WasShutdown = TRUE;
            }
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else if (Srb->Function == SRB_FUNCTION_RESET_DEVICE ||
                   Srb->Function == SRB_FUNCTION_RESET_LOGICAL_UNIT) {
            NvmeResetControllerState(HwDeviceExtension, e);
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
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

    NvmeEnsureReadyAfterShutdown(e);

    switch (Srb->Cdb[0]) {
    case SCSIOP_INQUIRY: {
        UCHAR inq[36];
        ULONG i, n;
        if (!e->Dev.ready) {
            Srb->SrbStatus = SRB_STATUS_SELECTION_TIMEOUT;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
            ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
            return TRUE;
        }
        if ((Srb->Cdb[1] & 0x03u) != 0u) {
            NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_CDB_FIELD, 0u);
            NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
            return TRUE;
        }
        for (i = 0u; i < 36u; i++) inq[i] = ' ';
#ifdef WIN2K
        inq[0] = 0x00u; inq[1] = 0x00u; inq[2] = 0x04u; inq[3] = 0x02u;
#else
        inq[0] = 0x00u; inq[1] = 0x00u; inq[2] = 0x02u; inq[3] = 0x02u;
#endif
        inq[4] = 31u;   inq[5] = 0x00u; inq[6] = 0x00u; inq[7] = 0x00u;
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

    case SCSIOP_REQUEST_SENSE:
        if (Srb->DataBuffer && Srb->DataTransferLength > 0u) {
            Srb->DataTransferLength = NvmeFillSense(e, Srb->DataBuffer, Srb->DataTransferLength);
        }
        NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;

    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_MEDIUM_REMOVAL:
        if (!e->Dev.ready) {
            NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
            status = SRB_STATUS_ERROR;
        } else {
            NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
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
        if (!Srb->DataBuffer || Srb->DataTransferLength < 8u) {
            NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
            status = SRB_STATUS_DATA_OVERRUN;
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
        ScsiPortMoveMemory(Srb->DataBuffer, cap, 8u);
        Srb->DataTransferLength = 8u;
        NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;
    }

    case SCSIOP_READ_CAPACITY16: {
        UCHAR cap16[32];
        ULONGLONG lastLba = (e->Dev.total_blocks > 0ULL) ? (e->Dev.total_blocks - 1ULL) : 0ULL;
        ULONG blkSz = e->Dev.block_size;
        ULONG i, n;
        if (!e->Dev.ready) {
            NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
            status = SRB_STATUS_ERROR;
            break;
        }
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
        NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;
    }

    case SCSIOP_MODE_SENSE: {
        UCHAR pageCode = (UCHAR)(Srb->Cdb[2] & 0x3Fu);
        UCHAR pageCtrl = (UCHAR)((Srb->Cdb[2] >> 6) & 0x03u);
        UCHAR ms[24];
        ULONG totalLen, i, n;

        for (i = 0u; i < sizeof(ms); i++) ms[i] = 0u;
        if (pageCode == 0x08u || pageCode == 0x3Fu) {
            /* Caching Mode Page (0x08): report WCE=1 when Volatile Write Cache is active */
            ms[0] = 23u;
            ms[4] = 0x08u;
            ms[5] = 0x12u;
            ms[6] = (pageCtrl != 1u && e->Dev.vwc_present) ? 0x04u : 0x00u;
            totalLen = 24u;
        } else if (pageCode == 0x00u) {
            ms[0] = 3u;
            totalLen = 4u;
        } else {
            NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_CDB_FIELD, 0u);
            status = SRB_STATUS_ERROR;
            break;
        }
        n = (Srb->DataTransferLength < totalLen) ? Srb->DataTransferLength : totalLen;
        if (Srb->DataBuffer && n > 0u) {
            ScsiPortMoveMemory(Srb->DataBuffer, ms, n);
        }
        Srb->DataTransferLength = n;
        NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;
    }

    case SCSIOP_MODE_SENSE10: {
        UCHAR pageCode = (UCHAR)(Srb->Cdb[2] & 0x3Fu);
        UCHAR pageCtrl = (UCHAR)((Srb->Cdb[2] >> 6) & 0x03u);
        UCHAR ms10[28];
        ULONG totalLen, i, n;

        for (i = 0u; i < sizeof(ms10); i++) ms10[i] = 0u;
        if (pageCode == 0x08u || pageCode == 0x3Fu) {
            ms10[1]  = 26u;
            ms10[8]  = 0x08u;
            ms10[9]  = 0x12u;
            ms10[10] = (pageCtrl != 1u && e->Dev.vwc_present) ? 0x04u : 0x00u;
            totalLen = 28u;
        } else if (pageCode == 0x00u) {
            ms10[1] = 6u;
            totalLen = 8u;
        } else {
            NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_CDB_FIELD, 0u);
            status = SRB_STATUS_ERROR;
            break;
        }
        n = (Srb->DataTransferLength < totalLen) ? Srb->DataTransferLength : totalLen;
        if (Srb->DataBuffer && n > 0u) {
            ScsiPortMoveMemory(Srb->DataBuffer, ms10, n);
        }
        Srb->DataTransferLength = n;
        NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;
    }

    case SCSIOP_SYNCHRONIZE_CACHE: {
        NvmeEnsureReadyAfterShutdown(e);
        if (!e->Dev.ready) {
            NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
            status = SRB_STATUS_ERROR;
            break;
        }
#ifndef WIN2K
        if (nvme_flush_sync(&e->Dev) != NVME_OK) {
            NvmeSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
            status = SRB_STATUS_ERROR;
        }
        break;
#else
        e->ActiveSrb = Srb;
        e->BounceMode = FALSE;
        e->ChunkSgMode = FALSE;
        e->WdTicks = 0u;
        if (nvme_start_flush(&e->Dev) == NVME_OK) {
            if (e->ActiveSrb == Srb) {
                ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NvmeWatchdog, NVME_WD_PERIOD_US);
            }
            return TRUE;
        }
        e->ActiveSrb = NULL;
        NvmeSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
        status = SRB_STATUS_ERROR;
        break;
#endif
    }

    case SCSIOP_VERIFY: {
        ULONGLONG lba = ((ULONGLONG)Srb->Cdb[2] << 24) | ((ULONGLONG)Srb->Cdb[3] << 16) |
                        ((ULONGLONG)Srb->Cdb[4] << 8)  | ((ULONGLONG)Srb->Cdb[5]);
        ULONG blocks = ((ULONG)Srb->Cdb[7] << 8) | (ULONG)Srb->Cdb[8];
        if (!e->Dev.ready) {
            NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
            status = SRB_STATUS_ERROR;
        } else if (blocks > 0u &&
                   (e->Dev.total_blocks == 0ULL ||
                    lba >= e->Dev.total_blocks || (ULONGLONG)blocks > e->Dev.total_blocks - lba)) {
            NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0u);
            status = SRB_STATUS_ERROR;
        } else {
            NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        }
        break;
    }

    case SCSIOP_READ6:
    case SCSIOP_WRITE6: {
        ULONGLONG lba = (((ULONG)Srb->Cdb[1] & 0x1Fu) << 16) |
                        ((ULONG)Srb->Cdb[2] << 8) | ((ULONG)Srb->Cdb[3]);
        ULONG blocks = Srb->Cdb[4] ? (ULONG)Srb->Cdb[4] : 256u;
        return NvmeHandleReadWrite(HwDeviceExtension, e, Srb,
                                   (Srb->Cdb[0] == SCSIOP_WRITE6) ? TRUE : FALSE, lba, blocks);
    }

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

#if defined(WIN2K) && !defined(WINNT4)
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
        if (e->Dev.ready) {
            /* Mask legacy INTx BEFORE polling final CQE / synchronous flush so
             * HwInterrupt cannot preempt below DIRQL and steal the completion! */
            osal_w32(e->Dev.mmio, NVME_REG_INTMS, 0xFFFFFFFFu);
            (void)osal_r32(e->Dev.mmio, NVME_REG_INTMS);
            if (e->ActiveSrb != NULL && !e->BounceMode && !e->ChunkSgMode) {
                ULONG spins = 100000u; /* up to 1 s for final in-flight I/O */
                while (e->ActiveSrb != NULL && spins-- > 0u) {
                    int done = 0, st = NVME_OK;
                    if (nvme_handle_irq(&e->Dev, &done, &st) && done) {
                        PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;
                        e->ActiveSrb = NULL;
                        srb->SrbStatus = (st == NVME_OK) ? SRB_STATUS_SUCCESS : SRB_STATUS_ERROR;
                        srb->ScsiStatus = (st == NVME_OK) ? SCSISTAT_GOOD : SCSISTAT_CHECK_CONDITION;
                        ScsiPortNotification(RequestComplete, HwDeviceExtension, srb);
                        break;
                    }
                    ScsiPortStallExecution(10u);
                }
            }
            if (e->ActiveSrb == NULL) {
                (void)nvme_flush_sync(&e->Dev);
            }
            nvme_shutdown(&e->Dev);
        }
        e->ActiveSrb = NULL;
        e->BounceMode = FALSE;
        e->ChunkSgMode = FALSE;
        e->WdTicks = 0u;
        return ScsiAdapterControlSuccess;
    case ScsiRestartAdapter:
        NvmeConfigurePciAndDisableMsi(HwDeviceExtension, e->BusNumber, e->SlotNumber);
        e->WasShutdown = FALSE;
        e->ActiveSrb = NULL;
        e->BounceMode = FALSE;
        e->ChunkSgMode = FALSE;
        e->WdTicks = 0u;
        return (nvme_init(&e->Dev, 1) == NVME_OK)
               ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
    default:
        return ScsiAdapterControlUnsuccessful;
    }
}
#endif

ULONG NTAPI DriverEntry(PVOID DriverObject, PVOID RegistryPath) {
    HW_INITIALIZATION_DATA hwInit;
    ULONG i;
    PUCHAR p = (PUCHAR)&hwInit;

#ifdef WINNT4
    static NVME_NT4_SCAN s_nt4Scan;
#endif

    for (i = 0u; i < sizeof(hwInit); i++) p[i] = 0;

#if defined(WIN2K) && !defined(WINNT4)
    hwInit.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    hwInit.HwAdapterControl = NvmeAdapterControl;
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

#ifdef WINNT4
    s_nt4Scan.LastBus = 0xFFFFFFFFu;
    s_nt4Scan.NextDevFn = 0u;
    return ScsiPortInitialize(DriverObject, RegistryPath, &hwInit, &s_nt4Scan);
#else
    return ScsiPortInitialize(DriverObject, RegistryPath, &hwInit, NULL);
#endif
}
