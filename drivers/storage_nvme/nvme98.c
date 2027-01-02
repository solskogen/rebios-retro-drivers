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
 *   - Win98 / 98SE: synchronous polled zero-copy PRP1/PRP2 + 4 KiB PRP list DMA
 *     (INTx masked), 512 KiB WB-cached VMM sequential read-ahead prefetcher, and
 *     WB-cached multi-page bounce fallback via ScsiPortRead/WriteRegisterBufferUchar
 */
#if !defined(_AMD64_) && !defined(_X86_)
#define _X86_ 1
#endif

#include <ntdef.h>
#include <miniport.h>
#include <srb.h>
#include <scsi.h>

#include "nvme_core.h"
#include "fat_trim.h"
#ifndef WIN2K
#include "rebios_mtrr.h"
#include "nvme98_prof.h"
#endif

#define NVME_TRIM_MAX_EXTS          16u     /* Max coalesced write extents per /TRIM anchor capture */

#ifndef _WIN64
#define NVME_MAX_TRANSFER_LEN       524288u /* 512 KiB per SRB on 32-bit Win98/NT4/2k/XP (<= 129 PRP entries) */
#define NVME_MAX_PHYS_BREAKS        128u    /* <= 129 SG pages -> fits easily in 512-entry PRP page */
#else
#define NVME_MAX_TRANSFER_LEN       131072u /* 128 KiB per SRB on XP x64 (>4 GiB HAL map-register pool) */
#define NVME_MAX_PHYS_BREAKS        33u
#endif

#ifdef WIN2K
#define NVME_MINIPORT_DMA_PAGES     6u      /* ASQ, ACQ, IOSQ, IOCQ, Scratch, PRP List (24 KiB) */
#define NVME_DMA_UNCACHED_BYTES     ((NVME_MINIPORT_DMA_PAGES + 1u) * NVME_PAGE_SIZE)
#define NVME_DMA_UNCACHED_EXACT     (NVME_MINIPORT_DMA_PAGES * NVME_PAGE_SIZE)
#else
#define NVME_WIN98_FAST_BOUNCE_PGS  8u      /* 32 KiB multi-page bounce window (< 64 KiB VMM/DMA limit) */
#define NVME_WIN98_MID_BOUNCE_PGS   4u      /* 16 KiB intermediate fallback window */
#define NVME_WIN98_PREFETCH_4M_PGS  1024u   /* 4 MiB (8 x 512 KiB) WB-cached QD=28 sliding read-ahead pool */
#define NVME_WIN98_PREFETCH_MAX_PGS 512u    /* 2 MiB (8 x 256 KiB / 4 x 512 KiB) fallback read-ahead pool */
#define NVME_WIN98_PREFETCH_1M_PGS  256u    /* 1 MiB fallback read-ahead pool */
#define NVME_WIN98_PREFETCH_HI_PGS  128u    /* 512 KiB fallback read-ahead pool */
#define NVME_WIN98_PREFETCH_MID_PGS 64u     /* 256 KiB fallback read-ahead pool */
#define NVME_WIN98_PREFETCH_MIN_PGS 32u     /* 128 KiB low-memory fallback read-ahead pool */
#define NVME_WIN98_PF_MAX_RING      4u      /* 4-way ring (8 slots/buf -> slots 0..31, continuous QD=24) */
#define NVME_WIN98_PF_MAX_SLOTS_BUF 8u      /* 8 x 128 KiB = 1 MiB/buf (matches 1 MiB ReadFile 1:1) */
#define NVME_WIN98_SEQ_SLOTS        4u      /* Metadata-immune multi-stream sequential tracker */
#define NVME_WIN98_JUMP_ENTRIES     32u     /* Learned FAT32 extent-transition splice table */
#define NVME_WIN98_MBOX_CANDS       16u     /* Recent 4K..64K write LBA ring for NV98MBOX arming */
#define PF_BUF_EMPTY                0u
#define PF_BUF_INFLIGHT             1u
#define PF_BUF_READY                2u
#define NVME_MINIPORT_DMA_PAGES     (5u + NVME_WIN98_FAST_BOUNCE_PGS) /* 52 KiB (ASQ, ACQ, IOSQ, IOCQ, PRP, 8x4K) */
#define NVME_MINIPORT_MID_PAGES     (5u + NVME_WIN98_MID_BOUNCE_PGS)  /* 36 KiB (ASQ, ACQ, IOSQ, IOCQ, PRP, 4x4K) */
#define NVME_MINIPORT_MIN_PAGES     6u      /* 24 KiB low-memory fallback (dedicated 4K PRP + 4K bounce) */
#define NVME_DMA_UNCACHED_BYTES     ((NVME_MINIPORT_DMA_PAGES + 1u) * NVME_PAGE_SIZE) /* 56 KiB (< 64 KiB) */
#define NVME_DMA_UNCACHED_MID_BYTES ((NVME_MINIPORT_MID_PAGES + 1u) * NVME_PAGE_SIZE) /* 40 KiB */
#define NVME_DMA_UNCACHED_MIN_BYTES ((NVME_MINIPORT_MIN_PAGES + 1u) * NVME_PAGE_SIZE) /* 28 KiB */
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
#ifndef SCSIOP_WRITE_BUFFER
#define SCSIOP_WRITE_BUFFER         0x3Bu
#endif
#ifndef SRB_FUNCTION_IO_CONTROL
#define SRB_FUNCTION_IO_CONTROL     0x02u
#endif

#pragma pack(push, 1)
typedef struct _NVME_SRB_IO_CTL {
    ULONG HeaderLength;
    UCHAR Signature[8];
    ULONG Timeout;
    ULONG ControlCode;
    ULONG ReturnCode;
    ULONG Length;
} NVME_SRB_IO_CTL;
#pragma pack(pop)

typedef char nvme_srb_ioctl_size_check[(sizeof(NVME_SRB_IO_CTL) == 28u) ? 1 : -1];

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
#endif
    nvme_sg_entry_t     SgBuf[NVME_MAX_PHYS_BREAKS + 4u];
    nvme_sg_entry_t     SgSlice[NVME_MAX_PHYS_BREAKS + 4u];

    UCHAR               LastSenseKey;
    UCHAR               LastAsc;
    UCHAR               LastAscq;

    /* Cross-OS Ring-0 NVMe TRIM anchor, bounds firewall & write-generation guard */
    BOOLEAN             TrimCaptureArmed;
    ULONG               TrimCaptureNonce;
    ULONG               TrimExtCount;
    ULONGLONG           TrimExtLba[NVME_TRIM_MAX_EXTS];
    ULONG               TrimExtBlks[NVME_TRIM_MAX_EXTS];
    ULONG               TrimWriteGen;
    BOOLEAN             TrimAnchorValid;
    ULONGLONG           TrimAnchorPhysLba;
    ULONG               TrimAnchorBlks;
    BOOLEAN             TrimSessionValid;
    ULONG               TrimSessionNonce;
    ULONGLONG           TrimVerifiedPartBaseLba;
    ULONGLONG           TrimVerifiedFatStartLba;
    ULONGLONG           TrimVerifiedDataStartLba;
    ULONGLONG           TrimVerifiedPartEndLba;
    ULONGLONG           TrimAnchorDirLba;
    ULONG               TrimAnchorDirBlks;
    ULONG               TrimLastBatchStatus;
    ULONG               TrimLastBatchVal;
    ULONG               TrimLastBatchAux;

#ifdef WIN2K
    ULONG               BusNumber;
    ULONG               SlotNumber;
    nvme_dsm_range_t    TrimStageRanges[NVME98_DSM_BATCH_MAX_RANGES];
#else
    ULONG               Win98BouncePages;
    nvme_sg_entry_t     Win98BounceSg[NVME_WIN98_FAST_BOUNCE_PGS];
    UCHAR               MapPhysThunk[32];
    UCHAR               PageAllocThunk[48];
    UCHAR               PageFreeThunk[24];
    UCHAR               HeapAllocThunk[24];
    UCHAR               CopyPtThunk[32];
    PUCHAR              Win98PrefetchVa;
    ULONG               Win98PrefetchPages;
    ULONG               Win98AllocSource;
    ULONG               Win98IocqWb;
    USHORT              PciVid;
    USHORT              PciDid;
    USHORT              PcieLnkSta;
    USHORT              PcieDevCtl;
    USHORT              RpDid;
    USHORT              RpDevCtl;
    nvme_sg_entry_t     Win98PrefetchSg[NVME_WIN98_PREFETCH_4M_PGS];
    PUCHAR              FastMapVa;
    volatile ULONG     *FastMapPte;
    ULONG               FastMapOrigPte;
    ULONG               FastMapStep;
    ULONG               PfRingCount;
    ULONG               PfSlotsPerBuf;
    UCHAR               PfBufState[NVME_WIN98_PF_MAX_RING];
    UCHAR               PfBufPending[NVME_WIN98_PF_MAX_RING];
    ULONG               PfTotalPending;
    ULONG               PfAgeSeq;
    ULONG               PfBufAge[NVME_WIN98_PF_MAX_RING];
    ULONGLONG           PfBufLba[NVME_WIN98_PF_MAX_RING];
    ULONG               PfBufBlocks[NVME_WIN98_PF_MAX_RING];
    int                 PfBufRc[NVME_WIN98_PF_MAX_RING];
    BOOLEAN             SeqSlotValid[NVME_WIN98_SEQ_SLOTS];
    ULONGLONG           SeqSlotEndLba[NVME_WIN98_SEQ_SLOTS];
    ULONG               SeqSlotStreak[NVME_WIN98_SEQ_SLOTS];
    ULONG               SeqNextEvict;
    ULONGLONG           LastBigSeqEndLba;
    ULONGLONG           LastBigReadLba;
    ULONGLONG           BenchFileStartLba;
    ULONGLONG           CanaryRunStartLba;
    ULONG               CanaryRunBlocks;
    ULONGLONG           CanaryLatchLba;
    ULONG               CanaryLatchBlocks;
    ULONGLONG           MboxCandLba[NVME_WIN98_MBOX_CANDS];
    UCHAR               MboxCandReads[NVME_WIN98_MBOX_CANDS];
    ULONG               MboxCandNext;
    BOOLEAN             TrimMailboxActive;
    ULONG               TrimMailboxRespLin;
    ULONGLONG           TrimMailboxLba;
    ULONG               TrimMailboxRespLen;
    UCHAR               TrimMailboxResp[256];
    ULONG               DirtyWriteSectors;
    ULONG               JumpNextIdx;
    ULONGLONG           JumpSrcEndLba[NVME_WIN98_JUMP_ENTRIES];
    ULONGLONG           JumpDstLba[NVME_WIN98_JUMP_ENTRIES];
    nvme98_prof_t       Prof;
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

#ifndef WIN2K
static __inline ULONG NvmePciCf8IrqSave(VOID) {
    ULONG fl;
    __asm__ __volatile__("pushfl\n\tcli\n\tpopl %0" : "=r"(fl) : : "memory");
    return fl;
}

static __inline VOID NvmePciCf8IrqRestore(ULONG fl) {
    __asm__ __volatile__("pushl %0\n\tpopfl" : : "r"(fl) : "memory", "cc");
}

static __inline ULONG NvmeInlPort(USHORT port) {
    ULONG v;
    __asm__ __volatile__("inl %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

static __inline VOID NvmeOutlPort(USHORT port, ULONG v) {
    __asm__ __volatile__("outl %0, %1" : : "a"(v), "Nd"(port));
}

static __inline VOID NvmeOutwPort(USHORT port, USHORT v) {
    __asm__ __volatile__("outw %0, %1" : : "a"(v), "Nd"(port));
}

static ULONG NvmePciReadCfgBlock(
    PVOID HwDeviceExtension,
    ULONG bus,
    ULONG slot,
    UCHAR *outBuf,
    ULONG len)
{
    ULONG got = ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration, bus, slot, outBuf, len);
    ULONG dev, fn, off, fl, origCf8;

    if (got >= len) {
        return got;
    }
    /* Win98 SCSIPORT.PDR filters ScsiPortGetBusData to the adapter's own bus;
     * fall back to atomic x86 PCI Configuration Mechanism #1 (0xCF8/0xCFC). */
    dev = slot & 0x1Fu;
    fn = (slot >> 5) & 0x07u;
    fl = NvmePciCf8IrqSave();
    origCf8 = NvmeInlPort(0x0CF8u);
    for (off = 0u; off + 4u <= len; off += 4u) {
        ULONG addr = 0x80000000u | ((bus & 0xFFu) << 16) |
                     (dev << 11) | (fn << 8) | (off & 0xFCu);
        ULONG v;
        NvmeOutlPort(0x0CF8u, addr);
        v = NvmeInlPort(0x0CFCu);
        outBuf[off + 0u] = (UCHAR)(v & 0xFFu);
        outBuf[off + 1u] = (UCHAR)((v >> 8) & 0xFFu);
        outBuf[off + 2u] = (UCHAR)((v >> 16) & 0xFFu);
        outBuf[off + 3u] = (UCHAR)((v >> 24) & 0xFFu);
    }
    NvmeOutlPort(0x0CF8u, origCf8);
    NvmePciCf8IrqRestore(fl);
    return len;
}

static VOID NvmePciWriteCfg16(
    PVOID HwDeviceExtension,
    ULONG bus,
    ULONG slot,
    ULONG regOff,
    USHORT val)
{
    ULONG dev = slot & 0x1Fu;
    ULONG fn = (slot >> 5) & 0x07u;
    ULONG fl, origCf8, addr;

    (void)ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                     bus, slot, &val, regOff, sizeof(val));
    fl = NvmePciCf8IrqSave();
    origCf8 = NvmeInlPort(0x0CF8u);
    addr = 0x80000000u | ((bus & 0xFFu) << 16) |
           (dev << 11) | (fn << 8) | (regOff & 0xFCu);
    NvmeOutlPort(0x0CF8u, addr);
    NvmeOutwPort((USHORT)(0x0CFCu + (regOff & 2u)), val);
    NvmeOutlPort(0x0CF8u, origCf8);
    NvmePciCf8IrqRestore(fl);
}
#else
static ULONG NvmePciReadCfgBlock(
    PVOID HwDeviceExtension,
    ULONG bus,
    ULONG slot,
    UCHAR *outBuf,
    ULONG len)
{
    return ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration, bus, slot, outBuf, len);
}

static VOID NvmePciWriteCfg16(
    PVOID HwDeviceExtension,
    ULONG bus,
    ULONG slot,
    ULONG regOff,
    USHORT val)
{
    (void)ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                     bus, slot, &val, regOff, sizeof(val));
}
#endif

static VOID NvmeTuneRootPortAndMps(
    PVOID HwDeviceExtension,
    ULONG epBus,
    ULONG epSlot,
    const UCHAR *epCfg,
    UCHAR epPcieCap)
{
    UCHAR rpCfg[256];
    BOOLEAN soleEndpoint = FALSE;
    ULONG rpDev, rpFn, k;

    if (epBus == 0u || epPcieCap < 0x40u) {
        return;
    }

    /* Only upgrade MPS when epBus is a dedicated point-to-point Root Port link */
    if ((epSlot & 0x1Fu) == 0u && (epCfg[0x0Eu] & 0x80u) == 0u) {
        ULONG d;
        soleEndpoint = TRUE;
        for (d = 1u; d < 32u; d++) {
            UCHAR hdr[4] = { 0xFFu, 0xFFu, 0xFFu, 0xFFu };
            ULONG got = NvmePciReadCfgBlock(HwDeviceExtension, epBus, d, hdr, sizeof(hdr));
            USHORT dVid = (USHORT)hdr[0] | ((USHORT)hdr[1] << 8);
            if (got >= 2u && dVid != 0xFFFFu && dVid != 0x0000u) {
                soleEndpoint = FALSE;
                break;
            }
        }
    }

    for (rpDev = 0u; rpDev < 32u; rpDev++) {
        for (rpFn = 0u; rpFn < 8u; rpFn++) {
            ULONG rpSlot = (rpFn << 5) | rpDev;
            ULONG rpLen, hops;
            USHORT rpVid, rpSts;
            UCHAR rpCap;

            for (k = 0u; k < sizeof(rpCfg); k++) rpCfg[k] = 0u;
            rpLen = NvmePciReadCfgBlock(HwDeviceExtension, 0u, rpSlot, rpCfg, sizeof(rpCfg));
            if (rpLen < 0x40u) {
                if (rpFn == 0u) break;
                continue;
            }
            rpVid = (USHORT)rpCfg[0] | ((USHORT)rpCfg[1] << 8);
            if (rpVid == 0xFFFFu || rpVid == 0x0000u) {
                if (rpFn == 0u) break;
                continue;
            }
            if ((rpCfg[0x0Eu] & 0x7Fu) == 0x01u && rpCfg[0x19u] == (UCHAR)epBus) {
                rpSts = (USHORT)rpCfg[6] | ((USHORT)rpCfg[7] << 8);
                if (rpSts & 0x0010u) {
                    rpCap = (UCHAR)(rpCfg[0x34u] & 0xFCu);
                    for (hops = 0u; hops < 48u && rpCap >= 0x40u && ((ULONG)rpCap + 0x14u) <= rpLen; hops++) {
                        UCHAR cid = rpCfg[rpCap];
                        UCHAR nxt = (UCHAR)(rpCfg[rpCap + 1u] & 0xFCu);
                        if (cid == 0x10u) {
                            ULONG rpDevCap = (ULONG)rpCfg[rpCap + 4u] | ((ULONG)rpCfg[rpCap + 5u] << 8);
                            ULONG epDevCap = (ULONG)epCfg[epPcieCap + 4u] | ((ULONG)epCfg[epPcieCap + 5u] << 8);
                            USHORT rpDevCtl = (USHORT)rpCfg[rpCap + 8u] | ((USHORT)rpCfg[rpCap + 9u] << 8);
                            USHORT rpLnkCtl = (USHORT)rpCfg[rpCap + 0x10u] | ((USHORT)rpCfg[rpCap + 0x11u] << 8);
                            USHORT epDevCtl = (USHORT)epCfg[epPcieCap + 8u] | ((USHORT)epCfg[epPcieCap + 9u] << 8);

                            /* 1. Disable downstream Root Port ASPM L0s/L1 */
                            if ((rpLnkCtl & 0x0003u) != 0u) {
                                USHORT newRpLnk = (USHORT)(rpLnkCtl & (USHORT)~0x0003u);
                                NvmePciWriteCfg16(HwDeviceExtension, 0u, rpSlot,
                                                  (ULONG)rpCap + 0x10u, newRpLnk);
                            }

                            /* 2. Upgrade Root Port + Endpoint MPS (128B -> 256B/512B) & Extended Tags */
                            if (soleEndpoint) {
                                ULONG rpMpss = rpDevCap & 0x07u;
                                ULONG epMpss = epDevCap & 0x07u;
                                ULONG commonMps = (rpMpss < epMpss) ? rpMpss : epMpss;
                                USHORT wantRpCtl = rpDevCtl;
                                USHORT wantEpCtl = epDevCtl;
                                if (commonMps > 2u) commonMps = 2u; /* Cap at 512B */
                                wantRpCtl = (USHORT)((wantRpCtl & (USHORT)~0x00E0u) | (USHORT)(commonMps << 5));
                                wantEpCtl = (USHORT)((wantEpCtl & (USHORT)~0x00E0u) | (USHORT)(commonMps << 5));
                                if ((epDevCap & 0x20u) != 0u && (rpDevCap & 0x20u) != 0u) {
                                    wantRpCtl = (USHORT)(wantRpCtl | 0x0100u);
                                    wantEpCtl = (USHORT)(wantEpCtl | 0x0100u);
                                }
                                if (wantRpCtl != rpDevCtl) {
                                    NvmePciWriteCfg16(HwDeviceExtension, 0u, rpSlot,
                                                      (ULONG)rpCap + 8u, wantRpCtl);
                                    rpDevCtl = wantRpCtl;
                                }
                                if (wantEpCtl != epDevCtl) {
                                    NvmePciWriteCfg16(HwDeviceExtension, epBus, epSlot,
                                                      (ULONG)epPcieCap + 8u, wantEpCtl);
                                }
                            }
#ifndef WIN2K
                            {
                                PNVME_DEV_EXT ext98 = (PNVME_DEV_EXT)HwDeviceExtension;
                                ext98->RpDid = (USHORT)rpCfg[2] | ((USHORT)rpCfg[3] << 8);
                                ext98->RpDevCtl = rpDevCtl;
                            }
#endif
                            return;
                        }
                        if (nxt == 0u || nxt == rpCap) break;
                        rpCap = nxt;
                    }
                }
                return;
            }
            if (rpFn == 0u && (rpCfg[0x0Eu] & 0x80u) == 0u) {
                break;
            }
        }
    }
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
#ifndef WIN2K
    {
        PNVME_DEV_EXT ext98 = (PNVME_DEV_EXT)HwDeviceExtension;
        ext98->PciVid = (USHORT)cfg[0] | ((USHORT)cfg[1] << 8);
        ext98->PciDid = (USHORT)cfg[2] | ((USHORT)cfg[3] << 8);
    }
#endif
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
        } else if (capId == 0x10u && ((ULONG)capPtr + 0x14u) <= len) {
            /* PCI Express Capability: disable endpoint + root-port ASPM L0s/L1,
             * negotiate 256B/512B MPS across the link, and record LNKSTA/DEVCTL. */
            USHORT devCtl = (USHORT)cfg[capPtr + 0x08u] | ((USHORT)cfg[capPtr + 0x09u] << 8);
            USHORT lnkCtl = (USHORT)cfg[capPtr + 0x10u] | ((USHORT)cfg[capPtr + 0x11u] << 8);
            USHORT lnkSta = (USHORT)cfg[capPtr + 0x12u] | ((USHORT)cfg[capPtr + 0x13u] << 8);
            if ((lnkCtl & 0x0003u) != 0u) {
                USHORT newLnk = (USHORT)(lnkCtl & (USHORT)~0x0003u);
                ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                           bus, slot, &newLnk, (ULONG)capPtr + 0x10u, sizeof(newLnk));
            }
            NvmeTuneRootPortAndMps(HwDeviceExtension, bus, slot, cfg, capPtr);
            if (NvmePciReadCfgBlock(HwDeviceExtension, bus, slot, cfg, sizeof(cfg)) >=
                ((ULONG)capPtr + 0x14u)) {
                devCtl = (USHORT)cfg[capPtr + 0x08u] | ((USHORT)cfg[capPtr + 0x09u] << 8);
                lnkSta = (USHORT)cfg[capPtr + 0x12u] | ((USHORT)cfg[capPtr + 0x13u] << 8);
            }
#ifndef WIN2K
            {
                PNVME_DEV_EXT ext98 = (PNVME_DEV_EXT)HwDeviceExtension;
                ext98->PcieDevCtl = devCtl;
                ext98->PcieLnkSta = lnkSta;
            }
#else
            (void)devCtl;
            (void)lnkSta;
#endif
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

static __inline ULONG NvmeReadCr3(VOID) {
    ULONG v;
    __asm__ __volatile__("movl %%cr3, %0" : "=r"(v));
    return v;
}

static __inline VOID NvmeWriteCr3(ULONG v) {
    __asm__ __volatile__("movl %0, %%cr3" : : "r"(v) : "memory");
}

static __inline ULONG NvmeReadCr4(VOID) {
    ULONG v;
    __asm__ __volatile__("movl %%cr4, %0" : "=r"(v));
    return v;
}

static __inline VOID NvmeWriteCr4(ULONG v) {
    __asm__ __volatile__("movl %0, %%cr4" : : "r"(v) : "memory");
}

static __inline ULONG NvmeIrqSave(VOID) {
    ULONG fl;
    __asm__ __volatile__("pushfl\n\tcli\n\tpopl %0" : "=r"(fl) : : "memory");
    return fl;
}

static __inline VOID NvmeIrqRestore(ULONG fl) {
    __asm__ __volatile__("pushl %0\n\tpopfl" : : "r"(fl) : "memory", "cc");
}

static __inline VOID NvmeInvlpg(PVOID va) {
    __asm__ __volatile__("invlpg (%0)" : : "r"(va) : "memory");
}
#endif

static __inline ULONGLONG NvmeRdtsc(VOID) {
    ULONG lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((ULONGLONG)hi << 32) | (ULONGLONG)lo;
}

#ifndef WIN2K
static VOID NvmeWin98ResetProf(PNVME_DEV_EXT e) {
    PUCHAR p = (PUCHAR)&e->Prof;
    ULONG i;
    for (i = 0u; i < sizeof(e->Prof); i++) p[i] = 0u;
    e->Prof.magic = NVME98_PROF_MAGIC;
    e->Prof.version = NVME98_PROF_VERSION;
    e->BenchFileStartLba = 0ULL;
    e->LastBigReadLba = 0ULL;
}

static VOID NvmeWin98ProfBucket(uint32_t *hist, ULONG totalBytes) {
    if (totalBytes <= 4096u) hist[0]++;
    else if (totalBytes <= 8192u) hist[1]++;
    else if (totalBytes <= 16384u) hist[2]++;
    else if (totalBytes <= 32768u) hist[3]++;
    else if (totalBytes <= 65536u) hist[4]++;
    else hist[5]++;
}

static VOID NvmeWin98ProfTraceRead(PNVME_DEV_EXT e, ULONGLONG lba, ULONG blocks, USHORT kind) {
    ULONG idx = e->Prof.trace_idx % NVME98_PROF_TRACE_LEN;
    e->Prof.trace_lba[idx] = (uint32_t)lba;
    e->Prof.trace_blks[idx] = (blocks > 0xFFFFu) ? 0xFFFFu : (uint16_t)blocks;
    e->Prof.trace_kind[idx] = kind;
    e->Prof.trace_idx++;
}

static VOID NvmeWin98PopulateProfMeta(PNVME_DEV_EXT e) {
    ULONG k;
    e->Prof.magic = NVME98_PROF_MAGIC;
    e->Prof.version = NVME98_PROF_VERSION;
    e->Prof.prefetch_pages = e->Win98PrefetchPages;
    e->Prof.alloc_source = (uint16_t)e->Win98AllocSource;
    e->Prof.lba_shift = (uint16_t)e->Dev.lba_shift;
    e->Prof.fast_map_ok = (e->FastMapPte != NULL) ? 1u : 0u;
    e->Prof.fast_map_step = (uint16_t)e->FastMapStep;
    e->Prof.max_xfer_bytes = e->Dev.max_xfer_bytes;
    e->Prof.nvme_vid = e->PciVid;
    e->Prof.nvme_did = e->PciDid;
    e->Prof.pcie_lnksta = e->PcieLnkSta;
    e->Prof.pcie_devctl = e->PcieDevCtl;
    {
        uint32_t hmpreMib = e->Dev.hmpre >> 8;
        if (hmpreMib > 0xFFFu) hmpreMib = 0xFFFu;
        e->Prof.nvme_power_info = ((uint32_t)e->Dev.power_state & 0xFFu) |
                                  (((uint32_t)e->Dev.npss & 0xFFu) << 8) |
                                  (((uint32_t)e->Dev.apsta & 1u) << 16) |
                                  (((uint32_t)e->Dev.vwc_present & 1u) << 17) |
                                  (((uint32_t)e->Dev.dsm_supported & 1u) << 18) |
                                  (((e->Dev.hmpre != 0u) ? 1u : 0u) << 19) |
                                  (hmpreMib << 20);
    }
    e->Prof.iocq_wb = (uint16_t)e->Win98IocqWb;
    e->Prof.rp_info = (uint32_t)e->RpDid | ((uint32_t)e->RpDevCtl << 16);
    for (k = 0u; k < sizeof(e->Prof.model); k++) {
        e->Prof.model[k] = e->Dev.model[k];
        if (e->Dev.model[k] == '\0') {
            for (k = k + 1u; k < sizeof(e->Prof.model); k++) e->Prof.model[k] = '\0';
            break;
        }
    }
}

static __inline VOID NvmeFastCopyBytes(UCHAR *dst, const UCHAR *src, ULONG len) {
    ULONG dwords = len >> 2;
    ULONG tail = len & 3u;
    if (dwords > 0u) {
        __asm__ __volatile__(
            "cld\n\t"
            "rep movsl"
            : "+D"(dst), "+S"(src), "+c"(dwords)
            :
            : "memory", "cc");
    }
    while (tail-- > 0u) {
        *dst++ = *src++;
    }
}

typedef struct _NVME_WIN98_PTE_CTX {
    PNVME_DEV_EXT           Ext;
    ULONG                   Cr3Val;
    volatile unsigned long *PdLin;
    ULONG                   CachedPtPhys;
    volatile unsigned long *CachedPtLin;
} NVME_WIN98_PTE_CTX;

static volatile unsigned long *NvmeWin98GetPd(void *ctx) {
    NVME_WIN98_PTE_CTX *c = (NVME_WIN98_PTE_CTX *)ctx;
    if (!c->PdLin) {
        c->PdLin = (volatile unsigned long *)NvmeMapPhysLinear(
            c->Ext, c->Cr3Val & 0xFFFFF000u, 0x1000u);
    }
    return c->PdLin;
}

static volatile unsigned long *NvmeWin98GetPt(void *ctx, unsigned long pde, unsigned long va) {
    NVME_WIN98_PTE_CTX *c = (NVME_WIN98_PTE_CTX *)ctx;
    ULONG ptPhys = (ULONG)(pde & 0xFFFFF000UL);
    (void)va;
    if (ptPhys != c->CachedPtPhys) {
        c->CachedPtLin = (volatile unsigned long *)NvmeMapPhysLinear(c->Ext, ptPhys, 0x1000u);
        c->CachedPtPhys = ptPhys;
    }
    return c->CachedPtLin;
}

/*
 * Win98 ScsiPortGetUncachedExtension marks its pages PCD=1 (Uncacheable).
 * While keeping ASQ/ACQ/IOSQ/IOCQ/PRP pages uncached, clear PCD|PWT on the
 * bounce buffer pages ONLY (normal WB DRAM; x86 PCIe DMA is hardware cache-coherent).
 * Without this, ScsiPortReadRegisterBufferUchar executes 1-byte uncached DRAM reads
 * (~26 ns/byte -> ~37 MB/s ceiling); with WB enabled, ERMSB rep movsb runs at >8 GB/s.
 */
static VOID NvmeEnableWin98BounceWb(
    PNVME_DEV_EXT e,
    PUCHAR *bounceVa,
    const uint64_t *bouncePa,
    ULONG pageCount)
{
    NVME_WIN98_PTE_CTX pctx;
    rebios_mtrr_pte32_ops_t pops;
    ULONG cr4Val, p, fixed = 0u;

    if (pageCount == 0u) return;

    cr4Val = NvmeReadCr4();
    pctx.Ext = e;
    pctx.Cr3Val = NvmeReadCr3();
    pctx.PdLin = NULL;
    pctx.CachedPtPhys = 0xFFFFFFFFu;
    pctx.CachedPtLin = NULL;

    pops.ctx = &pctx;
    pops.get_pd_va = NvmeWin98GetPd;
    pops.get_pt_va = NvmeWin98GetPt;
    pops.invlpg = NULL;

    for (p = 0u; p < pageCount; p++) {
        if (bouncePa[p] > 0xFFFFF000ULL) continue;
        fixed += (ULONG)rebios_mtrr_clear_ptes32(
            &pops,
            (unsigned long)cr4Val,
            (unsigned long)(ULONG_PTR)bounceVa[p],
            (unsigned long)bouncePa[p],
            NVME_PAGE_SIZE,
            NULL,
            NULL);
    }

    if (fixed > 0u) {
        ULONG fl = NvmeIrqSave();
        if ((cr4Val & 0x80u) != 0u) {
            NvmeWriteCr4(cr4Val & ~0x80u);
            NvmeWriteCr4(cr4Val);
        } else {
            NvmeWriteCr3(pctx.Cr3Val);
        }
        NvmeIrqRestore(fl);
    }
}

static VOID NvmeDiscardWin98Prefetch(PNVME_DEV_EXT e) {
    ULONG s;
    for (s = 0u; s < NVME_WIN98_PF_MAX_RING; s++) {
        e->PfBufState[s] = PF_BUF_EMPTY;
        e->PfBufPending[s] = 0u;
        e->PfBufAge[s] = 0u;
        e->PfBufLba[s] = 0ULL;
        e->PfBufBlocks[s] = 0u;
        e->PfBufRc[s] = NVME_OK;
    }
    e->PfTotalPending = 0u;
    e->PfAgeSeq = 0u;
    for (s = 0u; s < NVME_WIN98_SEQ_SLOTS; s++) {
        e->SeqSlotValid[s] = FALSE;
        e->SeqSlotEndLba[s] = 0ULL;
        e->SeqSlotStreak[s] = 0u;
    }
    e->SeqNextEvict = 0u;
    e->LastBigSeqEndLba = 0ULL;
    e->JumpNextIdx = 0u;
    for (s = 0u; s < NVME_WIN98_JUMP_ENTRIES; s++) {
        e->JumpSrcEndLba[s] = 0ULL;
        e->JumpDstLba[s] = 0ULL;
    }
}

static VOID NvmeWin98PollAsyncPrefetch(PNVME_DEV_EXT e, BOOLEAN countAsyncReady) {
    ULONG slotsPerBuf = (e->PfSlotsPerBuf > 0u) ? e->PfSlotsPerBuf : 4u;
    BOOLEAN anyPolled = FALSE;

    while (e->PfTotalPending > 0u) {
        uint16_t doneSlot = 0xFFFFu;
        int cqeSt = NVME_OK;
        ULONG b;
        if (!nvme_poll_cqe(&e->Dev, &doneSlot, &cqeSt)) {
            break;
        }
        anyPolled = TRUE;
        b = (ULONG)(doneSlot / slotsPerBuf);
        if (b < NVME_WIN98_PF_MAX_RING && e->PfBufPending[b] > 0u) {
            e->PfBufPending[b]--;
            e->PfTotalPending--;
            if (cqeSt != NVME_OK && e->PfBufRc[b] == NVME_OK) {
                e->PfBufRc[b] = cqeSt;
            }
            if (e->PfBufPending[b] == 0u) {
                if (e->PfBufRc[b] == NVME_OK) {
                    e->PfBufState[b] = PF_BUF_READY;
                    if (countAsyncReady) {
                        e->Prof.read_async_ready++;
                    }
                } else {
                    e->PfBufState[b] = PF_BUF_EMPTY;
                    e->PfBufBlocks[b] = 0u;
                }
            }
        } else {
            e->PfTotalPending--;
        }
    }
    if (anyPolled) {
        nvme_commit_cq(&e->Dev);
    }
}

/* Wait ONLY for ring buffer `bufIdx` (or all buffers when bufIdx >= PF_MAX_RING),
 * keeping downstream lookahead buffers streaming in hardware at QD=12..28. */
static VOID NvmeWin98WaitPrefetchTarget(PNVME_DEV_EXT e, ULONG bufIdx) {
    ULONGLONG t0;
    ULONG maxTicks, ticks = 0u, fastSpins = 0u;

    if (bufIdx < NVME_WIN98_PF_MAX_RING) {
        if (e->PfBufPending[bufIdx] == 0u) return;
    } else {
        if (e->PfTotalPending == 0u) {
            nvme_commit_cq(&e->Dev);
            return;
        }
    }

    t0 = NvmeRdtsc();
    maxTicks = (e->Dev.timeout_ms > 0u) ? (e->Dev.timeout_ms * 100u) : 500000u;

    for (;;) {
        ULONG prevPending = e->PfTotalPending;
        NvmeWin98PollAsyncPrefetch(e, FALSE);
        if (bufIdx < NVME_WIN98_PF_MAX_RING) {
            if (e->PfBufPending[bufIdx] == 0u) break;
        } else {
            if (e->PfTotalPending == 0u) break;
        }
        if (e->PfTotalPending != prevPending) {
            fastSpins = 0u;
            continue;
        }
        if (fastSpins < 2097152u) {
            fastSpins++;
            osal_cpu_pause();
            continue;
        }
        if (ticks >= maxTicks) {
            nvme_commit_cq(&e->Dev);
            NvmeDiscardWin98Prefetch(e);
            (void)nvme_init(&e->Dev, 0);
            break;
        }
        ScsiPortStallExecution(10u);
        ticks++;
    }
    nvme_commit_cq(&e->Dev);
    e->Prof.tsc_read_pf_io_k += (uint32_t)((NvmeRdtsc() - t0) >> 10);
}

static VOID NvmeInvalidateWin98Prefetch(PNVME_DEV_EXT e) {
    NvmeWin98WaitPrefetchTarget(e, NVME_WIN98_PF_MAX_RING);
    NvmeDiscardWin98Prefetch(e);
}

static VOID NvmeWin98RecordExtentJump(PNVME_DEV_EXT e, ULONGLONG srcEndLba, ULONGLONG dstLba) {
    ULONG j;
    if (srcEndLba == 0ULL || srcEndLba == dstLba) {
        return;
    }
    for (j = 0u; j < NVME_WIN98_JUMP_ENTRIES; j++) {
        if (e->JumpSrcEndLba[j] == srcEndLba) {
            e->JumpDstLba[j] = dstLba;
            return;
        }
    }
    j = e->JumpNextIdx & (NVME_WIN98_JUMP_ENTRIES - 1u);
    e->JumpNextIdx = (j + 1u) & (NVME_WIN98_JUMP_ENTRIES - 1u);
    e->JumpSrcEndLba[j] = srcEndLba;
    e->JumpDstLba[j] = dstLba;
}

static ULONG NvmeWin98ClampToJump(
    PNVME_DEV_EXT e,
    ULONGLONG startLba,
    ULONG wantBlks,
    ULONGLONG *outNextLba)
{
    ULONG j, bestBlks = wantBlks;
    ULONGLONG nextLba = startLba + (ULONGLONG)wantBlks;

    for (j = 0u; j < NVME_WIN98_JUMP_ENTRIES; j++) {
        ULONGLONG srcEnd = e->JumpSrcEndLba[j];
        if (srcEnd > startLba && (srcEnd - startLba) <= (ULONGLONG)bestBlks) {
            bestBlks = (ULONG)(srcEnd - startLba);
            nextLba = e->JumpDstLba[j];
        }
    }
    if (outNextLba) {
        *outNextLba = nextLba;
    }
    return bestBlks;
}

static ULONG NvmeWin98TrackSeqRead(PNVME_DEV_EXT e, ULONGLONG lba, ULONG blocks, ULONG totalBytes) {
    ULONG s, slot;
    if (totalBytes >= 32768u) {
        /* Latch once 16 MiB deep into the active sequential read benchmark so
         * loading x2l.exe afterwards never overwrites BenchFileStartLba. */
        if (e->BenchFileStartLba == 0ULL && e->Prof.hist_read[4] >= 256u &&
            lba >= 2048ULL && lba + 32768ULL <= e->Dev.total_blocks) {
            e->BenchFileStartLba = lba;
        }
        e->LastBigReadLba = lba;
    }
    for (s = 0u; s < NVME_WIN98_SEQ_SLOTS; s++) {
        if (e->SeqSlotValid[s] && e->SeqSlotEndLba[s] == lba) {
            e->SeqSlotEndLba[s] = lba + (ULONGLONG)blocks;
            if (e->SeqSlotStreak[s] < 64u) {
                e->SeqSlotStreak[s]++;
            }
            if (e->SeqSlotStreak[s] >= 3u || totalBytes >= 16384u) {
                e->LastBigSeqEndLba = lba + (ULONGLONG)blocks;
            }
            return e->SeqSlotStreak[s];
        }
    }
    /* Check if this LBA matches a previously learned FAT32 extent jump target */
    if (totalBytes >= 8192u && e->LastBigSeqEndLba != 0ULL && e->LastBigSeqEndLba != lba) {
        ULONG j;
        BOOLEAN wasKnownJump = FALSE;
        for (j = 0u; j < NVME_WIN98_JUMP_ENTRIES; j++) {
            if (e->JumpSrcEndLba[j] == e->LastBigSeqEndLba && e->JumpDstLba[j] == lba) {
                wasKnownJump = TRUE;
                break;
            }
        }
        NvmeWin98RecordExtentJump(e, e->LastBigSeqEndLba, lba);
        e->LastBigSeqEndLba = lba + (ULONGLONG)blocks;
        slot = e->SeqNextEvict & (NVME_WIN98_SEQ_SLOTS - 1u);
        e->SeqNextEvict = (slot + 1u) & (NVME_WIN98_SEQ_SLOTS - 1u);
        e->SeqSlotValid[slot] = TRUE;
        e->SeqSlotEndLba[slot] = lba + (ULONGLONG)blocks;
        e->SeqSlotStreak[slot] = wasKnownJump ? 24u : ((totalBytes >= 32768u) ? 2u : 1u);
        return e->SeqSlotStreak[slot];
    }
    if (totalBytes >= 32768u) {
        e->LastBigSeqEndLba = lba + (ULONGLONG)blocks;
    }
    slot = e->SeqNextEvict & (NVME_WIN98_SEQ_SLOTS - 1u);
    e->SeqNextEvict = (slot + 1u) & (NVME_WIN98_SEQ_SLOTS - 1u);
    e->SeqSlotValid[slot] = TRUE;
    e->SeqSlotEndLba[slot] = lba + (ULONGLONG)blocks;
    e->SeqSlotStreak[slot] = (totalBytes >= 32768u) ? 2u : 1u;
    return e->SeqSlotStreak[slot];
}

static PVOID NvmeWin98PageAlloc(PNVME_DEV_EXT e, ULONG nPages) {
    typedef ULONG (__cdecl *PAGE_ALLOC_FN)(
        ULONG nPages, ULONG pType, ULONG vm, ULONG alignMask,
        ULONG minPhys, ULONG maxPhys, ULONG *physAddr, ULONG flags);
    PAGE_ALLOC_FN fn;
    ULONG lin;

    if (nPages == 0u) return NULL;
    if (e->PageAllocThunk[0] == 0u) {
        /* VxDCall(VMM = 0x0001, _PageAllocate = 83 = 0x0053), 8 DWORD args (0x20 B) */
        static const UCHAR tmpl[42] = {
            0xFF, 0x74, 0x24, 0x20,
            0xFF, 0x74, 0x24, 0x20,
            0xFF, 0x74, 0x24, 0x20,
            0xFF, 0x74, 0x24, 0x20,
            0xFF, 0x74, 0x24, 0x20,
            0xFF, 0x74, 0x24, 0x20,
            0xFF, 0x74, 0x24, 0x20,
            0xFF, 0x74, 0x24, 0x20,
            0xCD, 0x20, 0x53, 0x00, 0x01, 0x00,
            0x83, 0xC4, 0x20,
            0xC3
        };
        ULONG k;
        for (k = 0u; k < sizeof(tmpl); k++) e->PageAllocThunk[k] = tmpl[k];
    }
    fn = (PAGE_ALLOC_FN)(PVOID)e->PageAllocThunk;
    /*
     * Win98 VMM _PageAllocate rule: when PAGEUSEALIGN is NOT set (required
     * after Init_Complete), AlignMask, minPhys, maxPhys, and PhysAddr MUST
     * all be 0 or VMM rejects the call and returns 0!
     */
    lin = fn(nPages, 1u /* PG_SYS */, 0u, 0u, 0u, 0u, NULL, 0x08u /* PAGEFIXED */);
    if (lin == 0u || lin == 0xFFFFFFFFu) {
        lin = fn(nPages, 1u /* PG_SYS */, 0u, 0u, 0u, 0u, NULL, 0x80u /* PAGELOCKED */);
    }
    if (lin == 0u || lin == 0xFFFFFFFFu) return NULL;
    return (PVOID)(ULONG_PTR)lin;
}

static VOID NvmeWin98PageFree(PNVME_DEV_EXT e, PVOID hMem) {
    typedef ULONG (__cdecl *PAGE_FREE_FN)(PVOID hMem, ULONG flags);
    PAGE_FREE_FN fn;

    if (!hMem) return;
    if (e->PageFreeThunk[0] == 0u) {
        /* VxDCall(VMM = 0x0001, _PageFree = 85 = 0x0055), 2 DWORD args (0x08 B) */
        static const UCHAR tmpl[18] = {
            0xFF, 0x74, 0x24, 0x08,
            0xFF, 0x74, 0x24, 0x08,
            0xCD, 0x20, 0x55, 0x00, 0x01, 0x00,
            0x83, 0xC4, 0x08,
            0xC3
        };
        ULONG k;
        for (k = 0u; k < sizeof(tmpl); k++) e->PageFreeThunk[k] = tmpl[k];
    }
    fn = (PAGE_FREE_FN)(PVOID)e->PageFreeThunk;
    (void)fn(hMem, 0u);
}

static PVOID NvmeWin98HeapAlloc(PNVME_DEV_EXT e, ULONG nBytes) {
    typedef ULONG (__cdecl *HEAP_ALLOC_FN)(ULONG nBytes, ULONG flags);
    HEAP_ALLOC_FN fn;
    ULONG lin;

    if (nBytes == 0u) return NULL;
    if (e->HeapAllocThunk[0] == 0u) {
        /* VxDCall(VMM = 0x0001, _HeapAllocate = 79 = 0x004F), 2 DWORD args (0x08 B) */
        static const UCHAR tmpl[18] = {
            0xFF, 0x74, 0x24, 0x08,
            0xFF, 0x74, 0x24, 0x08,
            0xCD, 0x20, 0x4F, 0x00, 0x01, 0x00,
            0x83, 0xC4, 0x08,
            0xC3
        };
        ULONG k;
        for (k = 0u; k < sizeof(tmpl); k++) e->HeapAllocThunk[k] = tmpl[k];
    }
    fn = (HEAP_ALLOC_FN)(PVOID)e->HeapAllocThunk;
    lin = fn(nBytes, 0u);
    if (lin == 0u || lin == 0xFFFFFFFFu) return NULL;
    return (PVOID)(ULONG_PTR)lin;
}

static BOOLEAN NvmeWin98CopyPageTable(PNVME_DEV_EXT e, ULONG linPgNum, ULONG *pteOut) {
    typedef ULONG (__cdecl *COPY_PT_FN)(
        ULONG linPgNum, ULONG nPages, ULONG *pageBuf, ULONG flags);
    COPY_PT_FN fn;
    ULONG pte = 0u;
    ULONG ok;

    if (!pteOut) return FALSE;
    if (e->CopyPtThunk[0] == 0u) {
        /* VxDCall(VMM = 0x0001, _CopyPageTable = 97 = 0x0061), 4 DWORD args (0x10 B) */
        static const UCHAR tmpl[26] = {
            0xFF, 0x74, 0x24, 0x10,
            0xFF, 0x74, 0x24, 0x10,
            0xFF, 0x74, 0x24, 0x10,
            0xFF, 0x74, 0x24, 0x10,
            0xCD, 0x20, 0x61, 0x00, 0x01, 0x00,
            0x83, 0xC4, 0x10,
            0xC3
        };
        ULONG k;
        for (k = 0u; k < sizeof(tmpl); k++) e->CopyPtThunk[k] = tmpl[k];
    }
    fn = (COPY_PT_FN)(PVOID)e->CopyPtThunk;
    ok = fn(linPgNum, 1u, &pte, 0u);
    if (ok != 0u && (pte & 1u) != 0u && (pte & 0xFFFFF000u) != 0u) {
        *pteOut = pte;
        return TRUE;
    }

    /* Direct CR3 -> PDE fallback (handles both 4 KiB PTs and 4 MiB PSE large pages) */
    {
        ULONG linAddr = linPgNum << 12;
        volatile ULONG *pd = (volatile ULONG *)NvmeMapPhysLinear(
            e, NvmeReadCr3() & 0xFFFFF000u, 0x1000u);
        ULONG pde;
        if (!pd) return FALSE;
        pde = pd[linAddr >> 22];
        if ((pde & 1u) == 0u) return FALSE;
        if ((pde & 0x80u) != 0u) {
            /* 4 MiB PSE page */
            pte = ((pde & 0xFFC00000u) | (linAddr & 0x003FF000u)) | (pde & 0x7Fu);
        } else {
            volatile ULONG *pt;
            if ((pde & 0xFFFFF000u) == 0u) return FALSE;
            pt = (volatile ULONG *)NvmeMapPhysLinear(e, pde & 0xFFFFF000u, 0x1000u);
            if (!pt) return FALSE;
            pte = pt[(linAddr >> 12) & 0x3FFu];
        }
        if ((pte & 1u) != 0u && (pte & 0xFFFFF000u) != 0u) {
            *pteOut = pte;
            return TRUE;
        }
    }
    return FALSE;
}

static VOID NvmeWin98InitFastMap(PNVME_DEV_EXT e) {
    PUCHAR mapVa;
    BOOLEAN fromPageAlloc = TRUE;
    ULONG origPte = 0u;
    volatile ULONG *pd;
    volatile ULONG *pt;
    volatile ULONG *ptePtr;
    ULONG pde, fl;
    BOOLEAN ok = FALSE;

    if (e->FastMapPte != NULL || !e->Win98PrefetchVa || e->Win98PrefetchPages == 0u) {
        return;
    }
    e->FastMapVa = NULL;
    e->FastMapPte = NULL;
    e->FastMapOrigPte = 0u;
    e->FastMapStep = 1u;

    mapVa = (PUCHAR)NvmeWin98PageAlloc(e, 1u);
    if (!mapVa || (((ULONG_PTR)mapVa) & NVME_PAGE_MASK) != 0u ||
        ((ULONG_PTR)mapVa) < 0x80000000u) {
        PVOID rawHeap;
        if (mapVa) NvmeWin98PageFree(e, mapVa);
        fromPageAlloc = FALSE;
        rawHeap = NvmeWin98HeapAlloc(e, 2u * NVME_PAGE_SIZE);
        if (!rawHeap) {
            e->FastMapStep = 2u;
            return;
        }
        mapVa = (PUCHAR)(((ULONG_PTR)rawHeap + (NVME_PAGE_SIZE - 1u)) &
                         ~(ULONG_PTR)(NVME_PAGE_SIZE - 1u));
        if (((ULONG_PTR)mapVa) < 0x80000000u) {
            e->FastMapStep = 3u;
            return;
        }
    }
    if (!NvmeWin98CopyPageTable(e, ((ULONG)(ULONG_PTR)mapVa) >> 12, &origPte)) {
        e->FastMapStep = 4u;
        if (fromPageAlloc) NvmeWin98PageFree(e, mapVa);
        return;
    }

    pd = (volatile ULONG *)NvmeMapPhysLinear(e, NvmeReadCr3() & 0xFFFFF000u, 0x1000u);
    if (!pd) {
        e->FastMapStep = 5u;
        if (fromPageAlloc) NvmeWin98PageFree(e, mapVa);
        return;
    }
    pde = pd[((ULONG)(ULONG_PTR)mapVa) >> 22];
    if ((pde & 0x81u) != 0x01u || (pde & 0xFFFFF000u) == 0u) {
        e->FastMapStep = 6u;
        if (fromPageAlloc) NvmeWin98PageFree(e, mapVa);
        return;
    }
    pt = (volatile ULONG *)NvmeMapPhysLinear(e, pde & 0xFFFFF000u, 0x1000u);
    if (!pt) {
        e->FastMapStep = 7u;
        if (fromPageAlloc) NvmeWin98PageFree(e, mapVa);
        return;
    }
    ptePtr = &pt[(((ULONG)(ULONG_PTR)mapVa) >> 12) & 0x3FFu];
    if (((*ptePtr) & 0xFFFFF000u) != (origPte & 0xFFFFF000u) ||
        e->Win98PrefetchSg[0].phys_addr > 0xFFFFF000ULL) {
        e->FastMapStep = 8u;
        if (fromPageAlloc) NvmeWin98PageFree(e, mapVa);
        return;
    }

    /* Hardware self-test: verify live PTE remap sees Win98PrefetchSg[0] coherently */
    fl = NvmeIrqSave();
    *(volatile ULONG *)(PVOID)e->Win98PrefetchVa = 0x52454231u;
    *(volatile ULONG *)(PVOID)mapVa = 0x11223344u;
    *ptePtr = ((ULONG)e->Win98PrefetchSg[0].phys_addr & 0xFFFFF000u) | 0x03u;
    NvmeInvlpg(mapVa);
    if (*(volatile ULONG *)(PVOID)mapVa == 0x52454231u) {
        ok = TRUE;
    }
    *ptePtr = origPte;
    NvmeInvlpg(mapVa);
    if (*(volatile ULONG *)(PVOID)mapVa != 0x11223344u) {
        ok = FALSE;
    }
    *(volatile ULONG *)(PVOID)e->Win98PrefetchVa = 0u;
    *(volatile ULONG *)(PVOID)mapVa = 0u;
    NvmeIrqRestore(fl);

    if (ok) {
        e->FastMapVa = mapVa;
        e->FastMapPte = ptePtr;
        e->FastMapOrigPte = origPte;
        e->FastMapStep = 100u;
    } else {
        e->FastMapStep = 9u;
        if (fromPageAlloc) NvmeWin98PageFree(e, mapVa);
    }
}

static VOID NvmeWin98InitPrefetchPool(PNVME_DEV_EXT e) {
    static const ULONG kTryPages[6] = {
        NVME_WIN98_PREFETCH_4M_PGS,
        NVME_WIN98_PREFETCH_MAX_PGS,
        NVME_WIN98_PREFETCH_1M_PGS,
        NVME_WIN98_PREFETCH_HI_PGS,
        NVME_WIN98_PREFETCH_MID_PGS,
        NVME_WIN98_PREFETCH_MIN_PGS
    };
    ULONG t;

    if (e->Win98PrefetchVa != NULL && e->Win98PrefetchPages > 0u) {
        return;
    }
    e->Win98PrefetchVa = NULL;
    e->Win98PrefetchPages = 0u;
    e->PfRingCount = NVME_WIN98_PF_MAX_RING;
    e->PfSlotsPerBuf = (e->Dev.prp_list2_va != NULL) ? NVME_WIN98_PF_MAX_SLOTS_BUF : 4u;

    for (t = 0u; t < 6u; t++) {
        ULONG wantPages = kTryPages[t];
        BOOLEAN fromPageAlloc = TRUE;
        PUCHAR va;
        ULONG basePg, p;
        BOOLEAN allResolved = TRUE;
        BOOLEAN anyUncached = FALSE;

        /* 4 MiB (8 x 512 KiB = 32 slots) requires the second 4 KiB PRP list page */
        if (wantPages > NVME_WIN98_PREFETCH_MAX_PGS && e->Dev.prp_list2_va == NULL) {
            continue;
        }
        va = (PUCHAR)NvmeWin98PageAlloc(e, wantPages);
        if (!va || (((ULONG_PTR)va) & NVME_PAGE_MASK) != 0u) {
            PVOID rawHeap;
            if (va) NvmeWin98PageFree(e, va);
            fromPageAlloc = FALSE;
            rawHeap = NvmeWin98HeapAlloc(e, (wantPages + 1u) * NVME_PAGE_SIZE);
            if (!rawHeap) continue;
            va = (PUCHAR)(((ULONG_PTR)rawHeap + (NVME_PAGE_SIZE - 1u)) &
                          ~(ULONG_PTR)(NVME_PAGE_SIZE - 1u));
        }

        basePg = ((ULONG)(ULONG_PTR)va) >> 12;
        for (p = 0u; p < wantPages; p++) {
            ULONG pte = 0u;
            if (!NvmeWin98CopyPageTable(e, basePg + p, &pte)) {
                allResolved = FALSE;
                break;
            }
            if ((pte & 0x18u) != 0u) {
                anyUncached = TRUE;
            }
            e->Win98PrefetchSg[p].phys_addr = (uint64_t)(pte & 0xFFFFF000u);
            e->Win98PrefetchSg[p].len = NVME_PAGE_SIZE;
        }
        if (allResolved) {
            if (anyUncached) {
                for (p = 0u; p < wantPages; p++) {
                    PUCHAR oneVa = va + p * NVME_PAGE_SIZE;
                    uint64_t onePa = e->Win98PrefetchSg[p].phys_addr;
                    NvmeEnableWin98BounceWb(e, &oneVa, &onePa, 1u);
                }
            }
            e->Win98PrefetchVa = va;
            e->Win98PrefetchPages = wantPages;
            e->Win98AllocSource = fromPageAlloc ? 1u : 2u;
            e->PfRingCount = NVME_WIN98_PF_MAX_RING;
            if (wantPages >= 512u && e->Dev.prp_list2_va != NULL) {
                e->PfSlotsPerBuf = NVME_WIN98_PF_MAX_SLOTS_BUF;
            } else {
                e->PfSlotsPerBuf = 4u;
            }
            NvmeWin98ResetProf(e);
            NvmeWin98InitFastMap(e);
            return;
        }
        if (fromPageAlloc) {
            NvmeWin98PageFree(e, va);
        }
    }
}

/*
 * Compute maximum blocks per 4-Way Ring prefetch buffer (up to 1 MiB =
 * 8 x 128 KiB slots per buffer, so Buf[0..3] own slots 0..31 simultaneously
 * across the two 4 KiB PRP list pages for continuous non-draining QD=24 with
 * zero 1 MiB ReadFile boundary splits).
 */
static ULONG NvmeWin98BufMaxBlocks(PNVME_DEV_EXT e) {
    ULONG ringCnt = (e->PfRingCount > 0u) ? e->PfRingCount : 4u;
    ULONG slotsPerBuf = (e->PfSlotsPerBuf > 0u) ? e->PfSlotsPerBuf : 4u;
    ULONG bufPages = e->Win98PrefetchPages / ringCnt;
    ULONG capBytes, subMaxBytes, maxBlks;

    if (!e->Win98PrefetchVa || bufPages == 0u) {
        return 0u;
    }
    capBytes = bufPages * NVME_PAGE_SIZE;
    subMaxBytes = 131072u;
    if (e->Dev.max_xfer_bytes > 0u && e->Dev.max_xfer_bytes < subMaxBytes) {
        subMaxBytes = e->Dev.max_xfer_bytes;
    }
    subMaxBytes &= ~NVME_PAGE_MASK;
    if (subMaxBytes < NVME_PAGE_SIZE) {
        return 0u;
    }
    if (capBytes > slotsPerBuf * subMaxBytes) {
        capBytes = slotsPerBuf * subMaxBytes;
    }
    maxBlks = capBytes >> e->Dev.lba_shift;
    if (maxBlks > 65536u) {
        maxBlks = 65536u;
    }
    return maxBlks;
}

static int NvmeWin98StartAsyncPrefetch(
    PNVME_DEV_EXT e,
    ULONG bufIdx,
    ULONGLONG startLba,
    ULONG wantBlks)
{
    ULONG ringCnt = (e->PfRingCount > 0u) ? e->PfRingCount : 4u;
    ULONG slotsPerBuf = (e->PfSlotsPerBuf > 0u) ? e->PfSlotsPerBuf : 4u;
    ULONG bufPages = e->Win98PrefetchPages / ringCnt;
    ULONG basePg, baseSlot, pfBytes, subMaxBytes, subMaxBlks;
    ULONG doneBlks = 0u, submitted = 0u;
    int finalRc = NVME_OK;

    if (bufIdx >= ringCnt || e->PfBufPending[bufIdx] != 0u ||
        !e->Win98PrefetchVa || bufPages == 0u || wantBlks == 0u) {
        return NVME_ERR_PARAM;
    }
    if (startLba >= e->Dev.total_blocks || (ULONGLONG)wantBlks > e->Dev.total_blocks - startLba) {
        return NVME_ERR_PARAM;
    }

    pfBytes = wantBlks << e->Dev.lba_shift;
    if (((pfBytes + NVME_PAGE_SIZE - 1u) >> 12) > bufPages) {
        return NVME_ERR_PARAM;
    }

    basePg = bufIdx * bufPages;
    baseSlot = bufIdx * slotsPerBuf;
    e->PfBufState[bufIdx] = PF_BUF_EMPTY;
    e->PfBufBlocks[bufIdx] = 0u;

    subMaxBytes = 131072u;
    if (e->Dev.max_xfer_bytes > 0u && e->Dev.max_xfer_bytes < subMaxBytes) {
        subMaxBytes = e->Dev.max_xfer_bytes;
    }
    subMaxBytes &= ~NVME_PAGE_MASK;
    if (subMaxBytes < NVME_PAGE_SIZE) {
        return NVME_ERR_UNALIGNED;
    }
    subMaxBlks = subMaxBytes >> e->Dev.lba_shift;
    if (subMaxBlks == 0u ||
        ((pfBytes + subMaxBytes - 1u) / subMaxBytes) > slotsPerBuf) {
        return NVME_ERR_PARAM;
    }

    while (doneBlks < wantBlks && submitted < slotsPerBuf) {
        ULONG rem = wantBlks - doneBlks;
        ULONG chunk = (rem > subMaxBlks) ? subMaxBlks : rem;
        ULONG byteOff = doneBlks << e->Dev.lba_shift;
        ULONG byteLen = chunk << e->Dev.lba_shift;
        ULONG pgOff = basePg + (byteOff >> 12);
        ULONG subPages = (byteLen + NVME_PAGE_SIZE - 1u) >> 12;
        ULONG subLast = byteLen & NVME_PAGE_MASK;
        int subRc;

        if (subPages == 0u || pgOff >= e->Win98PrefetchPages ||
            subPages > e->Win98PrefetchPages - pgOff) {
            finalRc = NVME_ERR_PARAM;
            break;
        }
        e->Win98PrefetchSg[pgOff + subPages - 1u].len =
            (subLast != 0u) ? subLast : NVME_PAGE_SIZE;
        subRc = nvme_submit_io_slot_ex(&e->Dev, (uint16_t)(baseSlot + submitted), 0,
                                       startLba + (ULONGLONG)doneBlks, chunk,
                                       &e->Win98PrefetchSg[pgOff], subPages, 0);
        e->Win98PrefetchSg[pgOff + subPages - 1u].len = NVME_PAGE_SIZE;
        if (subRc != NVME_OK) {
            finalRc = subRc;
            break;
        }
        submitted++;
        doneBlks += chunk;
    }

    if (submitted == 0u) {
        return (finalRc != NVME_OK) ? finalRc : NVME_ERR_IO;
    }

    e->PfBufState[bufIdx] = PF_BUF_INFLIGHT;
    e->PfBufPending[bufIdx] = (UCHAR)submitted;
    e->PfTotalPending += submitted;
    e->PfBufAge[bufIdx] = ++e->PfAgeSeq;
    e->PfBufLba[bufIdx] = startLba;
    e->PfBufBlocks[bufIdx] = doneBlks;
    e->PfBufRc[bufIdx] = finalRc;
    nvme_ring_iosq_doorbell(&e->Dev);

    if (finalRc != NVME_OK || doneBlks != wantBlks) {
        NvmeWin98WaitPrefetchTarget(e, bufIdx);
        e->PfBufState[bufIdx] = PF_BUF_EMPTY;
        e->PfBufBlocks[bufIdx] = 0u;
        return (finalRc != NVME_OK) ? finalRc : NVME_ERR_IO;
    }
    return NVME_OK;
}

static ULONG NvmeWin98PickRingBufMask(PNVME_DEV_EXT e, ULONG keepMask) {
    ULONG ringCnt = (e->PfRingCount > 0u) ? e->PfRingCount : 4u;
    ULONG b, best = ringCnt, bestAge = 0xFFFFFFFFu;

    for (b = 0u; b < ringCnt; b++) {
        if ((keepMask & (1u << b)) != 0u || e->PfBufPending[b] != 0u) continue;
        if (e->PfBufState[b] == PF_BUF_EMPTY) return b;
    }
    for (b = 0u; b < ringCnt; b++) {
        if ((keepMask & (1u << b)) != 0u || e->PfBufPending[b] != 0u) continue;
        if (e->PfBufAge[b] < bestAge) {
            bestAge = e->PfBufAge[b];
            best = b;
        }
    }
    return best;
}

static VOID NvmeWin98MaybeLaunchLookahead(
    PNVME_DEV_EXT e,
    ULONG activeBuf,
    ULONG totalBytes,
    ULONG streak)
{
    ULONG ringCnt = (e->PfRingCount > 0u) ? e->PfRingCount : 4u;
    ULONG maxAhead = (ringCnt > 1u) ? (ringCnt - 1u) : 1u;
    ULONG maxBlks = NvmeWin98BufMaxBlocks(e);
    ULONG wantAhead, step, keepMask, j;
    ULONGLONG activeEnd, cursorLba;

    /* Guard against 4 KiB random-read coincidences triggering 512K+ lookahead */
    if (totalBytes < 32768u && streak < 8u) {
        return;
    }
    if (maxBlks == 0u || activeBuf >= ringCnt ||
        e->PfBufState[activeBuf] != PF_BUF_READY) {
        return;
    }

    wantAhead = (streak >= 16u) ? maxAhead : ((streak >= 6u) ? 2u : 1u);
    if (wantAhead > maxAhead) {
        wantAhead = maxAhead;
    }
    keepMask = 1u << activeBuf;
    activeEnd = e->PfBufLba[activeBuf] + (ULONGLONG)e->PfBufBlocks[activeBuf];
    cursorLba = activeEnd;
    for (j = 0u; j < NVME_WIN98_JUMP_ENTRIES; j++) {
        if (e->JumpSrcEndLba[j] == activeEnd && e->JumpDstLba[j] < e->Dev.total_blocks) {
            cursorLba = e->JumpDstLba[j];
            break;
        }
    }

    for (step = 0u; step < wantAhead && cursorLba < e->Dev.total_blocks; step++) {
        ULONG k, vic, wantBlks;
        ULONGLONG availDisk, nextCursor;
        BOOLEAN exists = FALSE;

        for (k = 0u; k < ringCnt; k++) {
            if ((e->PfBufState[k] == PF_BUF_READY || e->PfBufState[k] == PF_BUF_INFLIGHT) &&
                e->PfBufLba[k] == cursorLba && e->PfBufBlocks[k] > 0u) {
                ULONGLONG kEnd = cursorLba + (ULONGLONG)e->PfBufBlocks[k];
                keepMask |= (1u << k);
                cursorLba = kEnd;
                for (j = 0u; j < NVME_WIN98_JUMP_ENTRIES; j++) {
                    if (e->JumpSrcEndLba[j] == kEnd && e->JumpDstLba[j] < e->Dev.total_blocks) {
                        cursorLba = e->JumpDstLba[j];
                        break;
                    }
                }
                exists = TRUE;
                break;
            }
        }
        if (exists) {
            continue;
        }

        vic = NvmeWin98PickRingBufMask(e, keepMask);
        if (vic >= ringCnt) {
            break;
        }
        availDisk = e->Dev.total_blocks - cursorLba;
        wantBlks = ((ULONGLONG)maxBlks > availDisk) ? (ULONG)availDisk : maxBlks;
        wantBlks = NvmeWin98ClampToJump(e, cursorLba, wantBlks, &nextCursor);
        if (wantBlks == 0u) {
            break;
        }
        if (NvmeWin98StartAsyncPrefetch(e, vic, cursorLba, wantBlks) != NVME_OK) {
            break;
        }
        keepMask |= (1u << vic);
        e->Prof.read_async_launches++;
        cursorLba = nextCursor;
    }
}

/* On-demand 16 MiB contiguous Ring-0 read probe (invoked ONLY by /NVMEPROF) */
static uint32_t NvmeWin98MeasureRawSlotsAt(PNVME_DEV_EXT e, ULONGLONG baseLba, ULONG qdSlots) {
    ULONG subBlks = 256u; /* 128 KiB @ 512B/sector */
    ULONG subPgs = 32u;
    ULONG maxHwSlots = (e->Dev.prp_list2_va != NULL) ? 32u : 16u;
    ULONG totalBursts, burst;
    ULONGLONG t0;

    if (e->Dev.lba_shift > 9u) {
        subBlks = 131072u >> e->Dev.lba_shift;
    }
    if (qdSlots == 0u || qdSlots > maxHwSlots || !e->Win98PrefetchVa ||
        e->Win98PrefetchPages < qdSlots * subPgs ||
        (e->Dev.max_xfer_bytes > 0u && e->Dev.max_xfer_bytes < 131072u) ||
        e->Dev.total_blocks < baseLba + 32768ULL) {
        return 0u;
    }
    totalBursts = 128u / qdSlots; /* 128 x 128 KiB = 16 MiB exact */
    t0 = NvmeRdtsc();

    for (burst = 0u; burst < totalBursts; burst++) {
        ULONG s, done = 0u, spins = 0u, ticks = 0u;
        for (s = 0u; s < qdSlots; s++) {
            ULONGLONG lba = baseLba + (ULONGLONG)((burst * qdSlots + s) * subBlks);
            if (nvme_submit_io_slot_ex(&e->Dev, (uint16_t)s, 0, lba, subBlks,
                                       &e->Win98PrefetchSg[s * subPgs], subPgs, 0) != NVME_OK) {
                return 0u;
            }
        }
        nvme_ring_iosq_doorbell(&e->Dev);
        while (done < qdSlots) {
            uint16_t ds = 0xFFFFu;
            int st = NVME_OK;
            if (nvme_poll_cqe(&e->Dev, &ds, &st)) {
                done++;
                spins = 0u;
                continue;
            }
            if (spins < 2097152u) {
                spins++;
                osal_cpu_pause();
                continue;
            }
            if (ticks >= 500000u) {
                nvme_commit_cq(&e->Dev);
                return 0u;
            }
            ScsiPortStallExecution(10u);
            ticks++;
        }
        nvme_commit_cq(&e->Dev);
    }
    return (uint32_t)((NvmeRdtsc() - t0) >> 10);
}

static VOID NvmeWin98RunRawReadProbe(PNVME_DEV_EXT e) {
    ULONG maxQd = (e->Win98PrefetchPages >= 1024u && e->Dev.prp_list2_va != NULL)
                  ? 32u : ((e->Win98PrefetchPages >= 512u) ? 16u : 8u);
    ULONGLONG probeLba = 65536ULL;
    nvme_smart_info_t smart;

    if (e->BenchFileStartLba >= 2048ULL &&
        e->BenchFileStartLba + 32768ULL <= e->Dev.total_blocks) {
        probeLba = e->BenchFileStartLba & ~7ULL; /* 4 KiB-align FTL probe LBA */
    } else if (e->LastBigReadLba >= 2048ULL &&
               e->LastBigReadLba + 32768ULL <= e->Dev.total_blocks) {
        probeLba = e->LastBigReadLba & ~7ULL;
    }
    NvmeInvalidateWin98Prefetch(e);
    e->Prof.raw_probe_lba = (uint32_t)probeLba;
    e->Prof.raw_unmap_qd16_tsc_k = NvmeWin98MeasureRawSlotsAt(e, 65536ULL, maxQd);
    e->Prof.raw_qd1_tsc_k = NvmeWin98MeasureRawSlotsAt(e, probeLba, 1u);
    e->Prof.raw_qd4_tsc_k = NvmeWin98MeasureRawSlotsAt(e, probeLba, 4u);
    e->Prof.raw_qd16_tsc_k = NvmeWin98MeasureRawSlotsAt(e, probeLba, maxQd);
    if (nvme_get_smart_info(&e->Dev, &smart) == NVME_OK && smart.valid) {
        e->Prof.smart_valid = 1u;
        e->Prof.smart_warn = smart.critical_warning;
        e->Prof.smart_avail_spare = smart.avail_spare;
        e->Prof.smart_pct_used = smart.percent_used;
        e->Prof.smart_temp_k = smart.temp_kelvin;
        e->Prof.smart_written_gib = smart.data_written_gib;
    }
    NvmeDiscardWin98Prefetch(e);
}

/*
 * Canary-verified 16 MiB scratch diagnostic (invoked ONLY by /NVMEPROF):
 * Verifies that both the head and 16th-MiB chunk of `CanaryLatchLba` carry
 * the exact 16-byte signature `"NV98CANARY_HEAD!"` written by `inst98.c` to
 * `C:\nvme98_b.tmp`, then either issues NVMe DSM Deallocate (TRIM) on that
 * 16 MiB scratch extent (`doTrim == TRUE`) or measures raw Ring-0 QD=maxQd
 * 16 MiB read cycles on it (`doTrim == FALSE`).
 */
static VOID NvmeWin98RunCanaryScratchOp(PNVME_DEV_EXT e, BOOLEAN doTrim, UCHAR *outBuf16) {
    static const UCHAR kSig[16] = {
        'N','V','9','8','C','A','N','A','R','Y','_','H','E','A','D','!'
    };
    ULONG wantBlks = 16777216u >> e->Dev.lba_shift;
    ULONG tailStep = 1048576u >> e->Dev.lba_shift;
    ULONG maxQd = (e->Win98PrefetchPages >= 1024u && e->Dev.prp_list2_va != NULL)
                  ? 32u : ((e->Win98PrefetchPages >= 512u) ? 16u : 8u);
    nvme_sg_entry_t sg;
    uint32_t status = 0u, val = 0u, lba32 = 0u;
    ULONG k;

    for (k = 0u; k < 16u; k++) outBuf16[k] = 0u;
    NvmeInvalidateWin98Prefetch(e);

    if (e->CanaryLatchBlocks < wantBlks || e->CanaryLatchLba < 2048ULL ||
        e->CanaryLatchLba + (ULONGLONG)wantBlks > e->Dev.total_blocks ||
        !e->Dev.scratch_va || e->Dev.scratch_phys == 0u) {
        status = 2u; /* No contiguous 16 MiB scratch extent latched */
    } else {
        BOOLEAN headOk = TRUE, tailOk = TRUE;
        lba32 = (uint32_t)e->CanaryLatchLba;
        (void)nvme_flush_sync(&e->Dev);
        sg.phys_addr = e->Dev.scratch_phys;
        sg.len = e->Dev.block_size;

        for (k = 0u; k < 16u; k++) e->Dev.scratch_va[k] = 0u;
        if (nvme_rw_sg_sync(&e->Dev, 0, e->CanaryLatchLba, 1u, &sg, 1u) != NVME_OK) {
            headOk = FALSE;
        } else {
            for (k = 0u; k < 16u; k++) {
                if (e->Dev.scratch_va[k] != kSig[k]) headOk = FALSE;
            }
        }

        for (k = 0u; k < 16u; k++) e->Dev.scratch_va[k] = 0u;
        if (nvme_rw_sg_sync(&e->Dev, 0,
                            e->CanaryLatchLba + (ULONGLONG)(wantBlks - tailStep),
                            1u, &sg, 1u) != NVME_OK) {
            tailOk = FALSE;
        } else {
            for (k = 0u; k < 16u; k++) {
                if (e->Dev.scratch_va[k] != kSig[k]) tailOk = FALSE;
            }
        }

        if (!headOk || !tailOk) {
            status = 3u; /* Canary signature mismatch (file fragmented or overwritten) */
        } else if (doTrim) {
            int rc = nvme_deallocate_sync(&e->Dev, e->CanaryLatchLba, wantBlks);
            status = (rc == NVME_OK) ? 1u : 4u;
            val = (uint32_t)(rc == NVME_OK ? wantBlks : (ULONG)(-rc));
        } else {
            status = 1u;
            val = NvmeWin98MeasureRawSlotsAt(e, e->CanaryLatchLba, maxQd);
        }
    }

    NvmeDiscardWin98Prefetch(e);
    /* Little-endian { magic="NV98", status, val, lba32 } */
    outBuf16[0]  = 'N'; outBuf16[1]  = 'V'; outBuf16[2]  = '9'; outBuf16[3]  = '8';
    outBuf16[4]  = (UCHAR)(status & 0xFFu);
    outBuf16[5]  = (UCHAR)((status >> 8) & 0xFFu);
    outBuf16[6]  = (UCHAR)((status >> 16) & 0xFFu);
    outBuf16[7]  = (UCHAR)((status >> 24) & 0xFFu);
    outBuf16[8]  = (UCHAR)(val & 0xFFu);
    outBuf16[9]  = (UCHAR)((val >> 8) & 0xFFu);
    outBuf16[10] = (UCHAR)((val >> 16) & 0xFFu);
    outBuf16[11] = (UCHAR)((val >> 24) & 0xFFu);
    outBuf16[12] = (UCHAR)(lba32 & 0xFFu);
    outBuf16[13] = (UCHAR)((lba32 >> 8) & 0xFFu);
    outBuf16[14] = (UCHAR)((lba32 >> 16) & 0xFFu);
    outBuf16[15] = (UCHAR)((lba32 >> 24) & 0xFFu);
}
#endif

static VOID NvmeRecordTrimWrite(
    PNVME_DEV_EXT e,
    ULONGLONG lba,
    ULONG blocks,
    ULONG totalBytes)
{
    if (e->TrimSessionValid) {
        ULONGLONG endLba = lba + (ULONGLONG)blocks;
        /* 1. Writes to unrelated partitions cannot affect this volume's free clusters. */
        if (endLba <= e->TrimVerifiedPartBaseLba || lba >= e->TrimVerifiedPartEndLba) {
            return;
        }
        /* 2. Writes wholly inside NVTRM_ID.TMP's Ring-0 fenced 4 KiB data block. */
        if (e->TrimAnchorValid && e->TrimAnchorBlks > 0u &&
            lba >= e->TrimAnchorPhysLba &&
            endLba <= e->TrimAnchorPhysLba + (ULONGLONG)e->TrimAnchorBlks) {
            return;
        }
        /* 3. Writes wholly inside NVTRM_ID.TMP's Ring-0 fenced root-dir timestamp sector/cluster
         *    (any file allocation >= 1 cluster ALWAYS writes to FAT1/FAT2 and/or another data
         *     cluster, both of which still increment TrimWriteGen below!). */
        if (e->TrimAnchorDirBlks > 0u &&
            lba >= e->TrimAnchorDirLba &&
            endLba <= e->TrimAnchorDirLba + (ULONGLONG)e->TrimAnchorDirBlks) {
            return;
        }
        /* 4. FAT32 FSInfo hint-sector updates in the reserved region (PartBaseLba + 1 .. FatStartLba),
         *    strictly excluding VBR sector 0, FAT1, FAT2, and all data clusters. */
        if (e->TrimVerifiedFatStartLba > e->TrimVerifiedPartBaseLba + 1ULL &&
            lba > e->TrimVerifiedPartBaseLba &&
            endLba <= e->TrimVerifiedFatStartLba) {
            return;
        }
    }
    e->TrimWriteGen++;
    if (e->TrimCaptureArmed && totalBytes >= 4096u) {
        if (e->TrimExtCount > 0u) {
            ULONG last = e->TrimExtCount - 1u;
            if (lba == e->TrimExtLba[last] + (ULONGLONG)e->TrimExtBlks[last]) {
                e->TrimExtBlks[last] += blocks;
            } else if (e->TrimExtCount < NVME_TRIM_MAX_EXTS) {
                e->TrimExtLba[e->TrimExtCount] = lba;
                e->TrimExtBlks[e->TrimExtCount] = blocks;
                e->TrimExtCount++;
            }
        } else {
            e->TrimExtLba[0] = lba;
            e->TrimExtBlks[0] = blocks;
            e->TrimExtCount = 1u;
        }
    }
}

static BOOLEAN NvmeWin98VerifyTrimSig12(
    PNVME_DEV_EXT e,
    ULONGLONG lba,
    const UCHAR sig12[12],
    ULONG expectedNonce)
{
    nvme_sg_entry_t sg;
    ULONG gotNonce, k;

    if (!e->Dev.scratch_va || e->Dev.scratch_phys == 0u || expectedNonce == 0u) {
        return FALSE;
    }
    sg.phys_addr = e->Dev.scratch_phys;
    sg.len = e->Dev.block_size;
    for (k = 0u; k < 16u; k++) e->Dev.scratch_va[k] = 0u;
    if (nvme_rw_sg_sync(&e->Dev, 0, lba, 1u, &sg, 1u) != NVME_OK) {
        return FALSE;
    }
    for (k = 0u; k < 12u; k++) {
        if (e->Dev.scratch_va[k] != sig12[k]) {
            return FALSE;
        }
    }
    gotNonce = (ULONG)e->Dev.scratch_va[12] |
               ((ULONG)e->Dev.scratch_va[13] << 8) |
               ((ULONG)e->Dev.scratch_va[14] << 16) |
               ((ULONG)e->Dev.scratch_va[15] << 24);
    return (gotNonce == expectedNonce) ? TRUE : FALSE;
}

static VOID NvmeWin98ClearTrimSession(PNVME_DEV_EXT e) {
    e->TrimCaptureArmed = FALSE;
    e->TrimCaptureNonce = 0u;
    e->TrimExtCount = 0u;
    e->TrimAnchorValid = FALSE;
    e->TrimAnchorPhysLba = 0ULL;
    e->TrimAnchorBlks = 0u;
    e->TrimSessionValid = FALSE;
    e->TrimSessionNonce = 0u;
    e->TrimVerifiedPartBaseLba = 0ULL;
    e->TrimVerifiedFatStartLba = 0ULL;
    e->TrimVerifiedDataStartLba = 0ULL;
    e->TrimVerifiedPartEndLba = 0ULL;
    e->TrimAnchorDirLba = 0ULL;
    e->TrimAnchorDirBlks = 0u;
    e->TrimLastBatchStatus = NVME98_TRIM_ST_NONE;
    e->TrimLastBatchVal = 0u;
    e->TrimLastBatchAux = 0u;
}

/*
 * Consolidated Cross-OS Ring-0 NVMe TRIM Control (Win98/Me Mailbox/ASPI +
 * NT4/Win2k/XP/XP64 IOCTL_SCSI_MINIPORT "NVME2KTR" 0x5500..0x5505):
 *   subOp == 0x00: Disarm/probe; returns `dsm_supported` status, `lba_shift` in
 *                  `val`, and `TrimWriteGen` in `lba32`.
 *   subOp == 0x01: Arm write capture and return fresh 32-bit nonce in `val`.
 *   subOp == 0x02: Legacy scratch-extent verify + deallocate (`"NV98TRIM_PG!"`).
 *   subOp == 0x03: Verify 4 KiB anchor file `"NV98ANCHOR!!"` + nonce on physical
 *                  NVMe media, latch `TrimAnchorPhysLba`, and return 64-bit
 *                  physical LBA (`val` = high32, `lba32` = low32).
 *   subOp == 0x04: Return last DSM session/batch (`0x3B55..0x3B56`) result.
 *   subOp == 0x05: Flush VWC and return live `TrimWriteGen` in `lba32`.
 */
static VOID NvmeWin98RunTrimCaptureOp(PNVME_DEV_EXT e, UCHAR subOp, UCHAR *outBuf16) {
    static const UCHAR kTrimPageSig[12] = {
        'N','V','9','8','T','R','I','M','_','P','G','!'
    };
    static const UCHAR kAnchorSig[12] = {
        'N','V','9','8','A','N','C','H','O','R','!','!'
    };
    uint32_t status = 0u, val = 0u, lba32 = 0u;
    ULONG pageBlks = (e->Dev.lba_shift <= 12u) ? (1u << (12u - e->Dev.lba_shift)) : 1u;
    ULONG minExtBlks = (e->Dev.lba_shift <= 16u) ? (1u << (16u - e->Dev.lba_shift)) : pageBlks;
    ULONG i, k;

    for (k = 0u; k < 16u; k++) outBuf16[k] = 0u;
#ifndef WIN2K
    NvmeInvalidateWin98Prefetch(e);
#endif

    if (subOp == 0x00u) {
        NvmeWin98ClearTrimSession(e);
        status = (e->Dev.ready && e->Dev.dsm_supported) ? NVME98_TRIM_ST_OK : NVME98_TRIM_ST_NO_DSM;
        val    = (uint32_t)e->Dev.lba_shift;
        lba32  = e->TrimWriteGen;
    } else if (subOp == 0x01u) {
        NvmeWin98ClearTrimSession(e);
        if (!e->Dev.ready || !e->Dev.dsm_supported) {
            status = NVME98_TRIM_ST_NO_DSM;
        } else {
            ULONG nonce = (e->TrimSessionNonce + e->TrimWriteGen + 0x9E3779B9u) ^ (ULONG)NvmeRdtsc();
            if (nonce == 0u) nonce = 0x52454231u;
            e->TrimCaptureNonce = nonce;
            e->TrimCaptureArmed = TRUE;
            status = NVME98_TRIM_ST_OK;
            val = nonce;
            lba32 = e->TrimWriteGen;
        }
    } else if (subOp == 0x02u) {
        ULONG nonce = e->TrimCaptureNonce;
        ULONG extCnt = e->TrimExtCount;
        ULONG trimmedBlks = 0u;

        e->TrimCaptureArmed = FALSE;
        e->TrimCaptureNonce = 0u;
        e->TrimExtCount = 0u;

        if (!e->Dev.ready || !e->Dev.dsm_supported) {
            status = NVME98_TRIM_ST_NO_DSM;
        } else if (nonce == 0u || extCnt == 0u) {
            status = NVME98_TRIM_ST_NO_EXTENT;
        } else {
            if (e->Dev.vwc_present) {
                (void)nvme_flush_sync(&e->Dev);
#ifndef WIN2K
                e->DirtyWriteSectors = 0u;
                e->Prof.flush_count++;
#endif
            }
            for (i = 0u; i < extCnt && i < NVME_TRIM_MAX_EXTS; i++) {
                ULONGLONG extLba = e->TrimExtLba[i];
                ULONG extBlks = e->TrimExtBlks[i];
                ULONGLONG tailLba;

                if (extBlks < minExtBlks || extBlks < pageBlks ||
                    extLba < 2048ULL || extLba + (ULONGLONG)extBlks > e->Dev.total_blocks) {
                    continue;
                }
                tailLba = extLba + (ULONGLONG)(extBlks - pageBlks);
                if (!NvmeWin98VerifyTrimSig12(e, extLba, kTrimPageSig, nonce) ||
                    !NvmeWin98VerifyTrimSig12(e, tailLba, kTrimPageSig, nonce)) {
                    continue;
                }
                if (nvme_deallocate_sync(&e->Dev, extLba, extBlks) == NVME_OK) {
                    if (trimmedBlks == 0u) {
                        lba32 = (uint32_t)extLba;
                    }
                    trimmedBlks += extBlks;
                }
            }
            status = (trimmedBlks > 0u) ? NVME98_TRIM_ST_OK : NVME98_TRIM_ST_BAD_SIG;
            val = trimmedBlks;
        }
    } else if (subOp == 0x03u) {
        ULONG nonce = e->TrimCaptureNonce;
        ULONG extCnt = e->TrimExtCount;
        BOOLEAN foundAnchor = FALSE;

        e->TrimCaptureArmed = FALSE;
        e->TrimExtCount = 0u;
        e->TrimAnchorValid = FALSE;

        if (!e->Dev.ready || !e->Dev.dsm_supported) {
            status = NVME98_TRIM_ST_NO_DSM;
        } else if (nonce == 0u || extCnt == 0u) {
            status = NVME98_TRIM_ST_NO_EXTENT;
        } else {
            if (e->Dev.vwc_present) {
                (void)nvme_flush_sync(&e->Dev);
#ifndef WIN2K
                e->DirtyWriteSectors = 0u;
                e->Prof.flush_count++;
#endif
            }
            for (i = 0u; i < extCnt && i < NVME_TRIM_MAX_EXTS && !foundAnchor; i++) {
                ULONGLONG extLba = e->TrimExtLba[i];
                ULONG extBlks = e->TrimExtBlks[i];
                ULONG offBlks;

                if (extBlks < pageBlks || extLba < 63ULL ||
                    extLba + (ULONGLONG)extBlks > e->Dev.total_blocks) {
                    continue;
                }
                for (offBlks = 0u;
                     offBlks + pageBlks <= extBlks && offBlks < (pageBlks * 16u);
                     offBlks += pageBlks) {
                    ULONGLONG candLba = extLba + (ULONGLONG)offBlks;
                    if (NvmeWin98VerifyTrimSig12(e, candLba, kAnchorSig, nonce)) {
                        e->TrimAnchorValid = TRUE;
                        e->TrimAnchorPhysLba = candLba;
                        e->TrimAnchorBlks = pageBlks;
                        status = NVME98_TRIM_ST_OK;
                        val = (uint32_t)(candLba >> 32);
                        lba32 = (uint32_t)(candLba & 0xFFFFFFFFULL);
                        foundAnchor = TRUE;
                        break;
                    }
                }
            }
            if (!foundAnchor) {
                e->TrimCaptureNonce = 0u;
                status = NVME98_TRIM_ST_BAD_SIG;
            }
        }
    } else if (subOp == 0x04u) {
        status = e->TrimLastBatchStatus;
        val    = e->TrimLastBatchVal;
        lba32  = e->TrimLastBatchAux;
    } else if (subOp == 0x05u) {
#ifdef WIN2K
        if (e->Dev.vwc_present) {
            (void)nvme_flush_sync(&e->Dev);
        }
#else
        if (e->Dev.vwc_present && e->DirtyWriteSectors > 0u) {
            (void)nvme_flush_sync(&e->Dev);
            e->DirtyWriteSectors = 0u;
            e->Prof.flush_count++;
        }
#endif
        status = e->TrimSessionValid ? NVME98_TRIM_ST_OK : NVME98_TRIM_ST_BAD_PARAM;
        val    = e->TrimSessionNonce;
        lba32  = e->TrimWriteGen;
    } else {
        status = NVME98_TRIM_ST_BAD_PARAM;
    }

#ifndef WIN2K
    NvmeDiscardWin98Prefetch(e);
#endif
    outBuf16[0]  = 'N'; outBuf16[1]  = 'V'; outBuf16[2]  = '9'; outBuf16[3]  = '8';
    outBuf16[4]  = (UCHAR)(status & 0xFFu);
    outBuf16[5]  = (UCHAR)((status >> 8) & 0xFFu);
    outBuf16[6]  = (UCHAR)((status >> 16) & 0xFFu);
    outBuf16[7]  = (UCHAR)((status >> 24) & 0xFFu);
    outBuf16[8]  = (UCHAR)(val & 0xFFu);
    outBuf16[9]  = (UCHAR)((val >> 8) & 0xFFu);
    outBuf16[10] = (UCHAR)((val >> 16) & 0xFFu);
    outBuf16[11] = (UCHAR)((val >> 24) & 0xFFu);
    outBuf16[12] = (UCHAR)(lba32 & 0xFFu);
    outBuf16[13] = (UCHAR)((lba32 >> 8) & 0xFFu);
    outBuf16[14] = (UCHAR)((lba32 >> 16) & 0xFFu);
    outBuf16[15] = (UCHAR)((lba32 >> 24) & 0xFFu);
}

/*
 * Consolidated Cross-OS Ring-0 NVMe DSM Session Firewall & Batch Deallocate:
 *   `subCmd == 0x55`: Validate `nvme98_dsm_session_init_t` against physical VBR CRC-32
 *                     at `part_base_lba` and verified anchor `TrimAnchorPhysLba`,
 *                     establishing the Ring-0 partition bounds firewall.
 *   `subCmd == 0x56`: Validate and execute up to 253 NVMe DSM Deallocate ranges in
 *                     a single NVMe command, aborting immediately if `TrimWriteGen`
 *                     changed or any range falls outside `[DataStartLba, PartEndLba)`.
 */
static VOID NvmeWin98RunDsmWriteBufferOp(
    PNVME_DEV_EXT e,
    UCHAR subCmd,
    const VOID *dataBuf,
    ULONG dataLen)
{
#ifndef WIN2K
    NvmeInvalidateWin98Prefetch(e);
#endif
    e->TrimLastBatchStatus = NVME98_TRIM_ST_BAD_PARAM;
    e->TrimLastBatchVal = 0u;
    e->TrimLastBatchAux = e->TrimWriteGen;

    if (!e->Dev.ready || !e->Dev.dsm_supported || !e->Dev.scratch_va || e->Dev.scratch_phys == 0u) {
        e->TrimLastBatchStatus = NVME98_TRIM_ST_NO_DSM;
        return;
    }
    if (!dataBuf) {
        return;
    }

    if (subCmd == 0x55u) {
        nvme98_dsm_session_init_t initPkt;
        nvme_sg_entry_t sg;
        uint32_t gotCrc;

        e->TrimSessionValid = FALSE;
        e->TrimSessionNonce = 0u;
        if (dataLen < sizeof(initPkt)) {
            return;
        }
        ScsiPortMoveMemory(&initPkt, (PVOID)(ULONG_PTR)dataBuf, sizeof(initPkt));
        if (initPkt.magic != NVME98_DSM_INIT_MAGIC ||
            !e->TrimAnchorValid ||
            e->TrimCaptureNonce == 0u ||
            initPkt.anchor_nonce != e->TrimCaptureNonce) {
            e->TrimLastBatchStatus = NVME98_TRIM_ST_BAD_SIG;
            return;
        }
        if (initPkt.part_base_lba < 1ULL ||
            initPkt.data_start_lba <= initPkt.part_base_lba ||
            initPkt.part_end_lba <= initPkt.data_start_lba ||
            initPkt.part_end_lba > e->Dev.total_blocks ||
            e->TrimAnchorPhysLba < initPkt.data_start_lba ||
            e->TrimAnchorPhysLba + (ULONGLONG)e->TrimAnchorBlks > initPkt.part_end_lba) {
            e->TrimLastBatchStatus = NVME98_TRIM_ST_BOUNDS_ERR;
            return;
        }

#ifdef WIN2K
        if (e->Dev.vwc_present) {
            (void)nvme_flush_sync(&e->Dev);
        }
#else
        if (e->Dev.vwc_present && e->DirtyWriteSectors > 0u) {
            (void)nvme_flush_sync(&e->Dev);
            e->DirtyWriteSectors = 0u;
            e->Prof.flush_count++;
        }
#endif
        sg.phys_addr = e->Dev.scratch_phys;
        sg.len = e->Dev.block_size;
        if (nvme_rw_sg_sync(&e->Dev, 0, initPkt.part_base_lba, 1u, &sg, 1u) != NVME_OK) {
            e->TrimLastBatchStatus = NVME98_TRIM_ST_IO_ERR;
            return;
        }
        gotCrc = fat_trim_crc32(e->Dev.scratch_va, 512u);
        if (gotCrc != initPkt.vbr_crc32) {
            e->TrimLastBatchStatus = NVME98_TRIM_ST_BAD_SIG;
            return;
        }

        e->TrimSessionNonce = (initPkt.anchor_nonce ^ gotCrc ^ (ULONG)NvmeRdtsc()) + 0x7F4A7C15u;
        if (e->TrimSessionNonce == 0u) e->TrimSessionNonce = 0x4E563938u;
        e->TrimCaptureNonce = 0u; /* Single-use anchor nonce consumed */
        e->TrimVerifiedPartBaseLba  = initPkt.part_base_lba;
        e->TrimVerifiedFatStartLba  = 0ULL;
        e->TrimVerifiedDataStartLba = initPkt.data_start_lba;
        e->TrimVerifiedPartEndLba   = initPkt.part_end_lba;
        e->TrimAnchorDirLba         = 0ULL;
        e->TrimAnchorDirBlks        = 0u;
        {
            fat_bpb_info_t vbrBpb;
            if (fat_trim_parse_bpb(e->Dev.scratch_va, 512u, &vbrBpb)) {
                ULONGLONG fatOffLba = fat_trim_vol_sec_to_nvme_lba(
                    (uint64_t)vbrBpb.rsvd_sec_cnt, vbrBpb.bps_shift, (uint8_t)e->Dev.lba_shift);
                if (fatOffLba > 1ULL &&
                    initPkt.part_base_lba + fatOffLba <= initPkt.data_start_lba) {
                    e->TrimVerifiedFatStartLba = initPkt.part_base_lba + fatOffLba;
                }
                if (initPkt.anchor_dir_vol_sec != 0u) {
                    uint32_t dirSec = initPkt.anchor_dir_vol_sec;
                    uint32_t dirSecCnt = 0u;
                    if (vbrBpb.is_fat32) {
                        if (dirSec >= vbrBpb.first_data_sec &&
                            dirSec <= vbrBpb.total_secs &&
                            (uint32_t)vbrBpb.sec_per_clus <= vbrBpb.total_secs - dirSec) {
                            dirSecCnt = (uint32_t)vbrBpb.sec_per_clus;
                        }
                    } else {
                        uint32_t rootStart = vbrBpb.rsvd_sec_cnt +
                                             (uint32_t)vbrBpb.num_fats * vbrBpb.fat_sz_secs;
                        if (dirSec >= rootStart && dirSec < vbrBpb.first_data_sec) {
                            dirSecCnt = 1u;
                        }
                    }
                    if (dirSecCnt > 0u) {
                        ULONGLONG dirLba = initPkt.part_base_lba + fat_trim_vol_sec_to_nvme_lba(
                            (uint64_t)dirSec, vbrBpb.bps_shift, (uint8_t)e->Dev.lba_shift);
                        ULONGLONG dirBlks64 = fat_trim_vol_sec_to_nvme_lba(
                            (uint64_t)dirSecCnt, vbrBpb.bps_shift, (uint8_t)e->Dev.lba_shift);
                        if (dirBlks64 == 0ULL) dirBlks64 = 1ULL;
                        if (dirLba > initPkt.part_base_lba &&
                            dirBlks64 <= 65536ULL &&
                            dirLba + dirBlks64 <= initPkt.part_end_lba) {
                            e->TrimAnchorDirLba  = dirLba;
                            e->TrimAnchorDirBlks = (ULONG)dirBlks64;
                        }
                    }
                }
            }
        }
        e->TrimSessionValid = TRUE;
        e->TrimLastBatchStatus = NVME98_TRIM_ST_OK;
        e->TrimLastBatchVal    = e->TrimSessionNonce;
        e->TrimLastBatchAux    = e->TrimWriteGen;
    } else if (subCmd == 0x56u) {
        uint32_t hdr[8];
        uint32_t magic, sessNonce, expGen, count, i, trimmedBlks = 0u;
        uint64_t partBase, dataStart;

        if (!e->TrimSessionValid || e->TrimSessionNonce == 0u || dataLen < 32u) {
            return;
        }
        ScsiPortMoveMemory(hdr, (PVOID)(ULONG_PTR)dataBuf, 32u);
        magic     = hdr[0];
        sessNonce = hdr[1];
        expGen    = hdr[2];
        count     = hdr[3];
        partBase  = (uint64_t)hdr[4] | ((uint64_t)hdr[5] << 32);
        dataStart = (uint64_t)hdr[6] | ((uint64_t)hdr[7] << 32);

        if (magic != NVME98_DSM_BATCH_MAGIC || sessNonce != e->TrimSessionNonce) {
            e->TrimLastBatchStatus = NVME98_TRIM_ST_BAD_SIG;
            return;
        }
        if (expGen != e->TrimWriteGen) {
            e->TrimLastBatchStatus = NVME98_TRIM_ST_WRITE_RACE;
            e->TrimLastBatchAux    = e->TrimWriteGen;
            return;
        }
        if (count == 0u || count > NVME98_DSM_BATCH_MAX_RANGES ||
            dataLen < 32u + count * 16u ||
            partBase != e->TrimVerifiedPartBaseLba ||
            dataStart != e->TrimVerifiedDataStartLba) {
            e->TrimLastBatchStatus = NVME98_TRIM_ST_BOUNDS_ERR;
            return;
        }

#ifdef WIN2K
        {
            const UCHAR *srcRng = (const UCHAR *)dataBuf + 32u;
            for (i = 0u; i < count; i++) {
                nvme98_dsm_range_wire_t wireRng;
                uint64_t slba;
                uint32_t nlb;

                ScsiPortMoveMemory(&wireRng, (PVOID)(ULONG_PTR)(srcRng + i * 16u), sizeof(wireRng));
                slba = wireRng.slba;
                nlb  = wireRng.nlb;
                if (nlb == 0u ||
                    slba < e->TrimVerifiedDataStartLba ||
                    slba >= e->TrimVerifiedPartEndLba ||
                    (uint64_t)nlb > e->TrimVerifiedPartEndLba - slba ||
                    (e->TrimAnchorValid &&
                     slba < e->TrimAnchorPhysLba + (ULONGLONG)e->TrimAnchorBlks &&
                     slba + (uint64_t)nlb > e->TrimAnchorPhysLba) ||
                    (e->TrimAnchorDirBlks > 0u &&
                     slba < e->TrimAnchorDirLba + (ULONGLONG)e->TrimAnchorDirBlks &&
                     slba + (uint64_t)nlb > e->TrimAnchorDirLba)) {
                    e->TrimLastBatchStatus = NVME98_TRIM_ST_BOUNDS_ERR;
                    return;
                }
                e->TrimStageRanges[i].cattr = 0u;
                e->TrimStageRanges[i].nlb   = nlb;
                e->TrimStageRanges[i].slba  = slba;
                trimmedBlks += nlb;
            }
            if (nvme_deallocate_ranges_sync(&e->Dev, e->TrimStageRanges, count) != NVME_OK) {
                e->TrimLastBatchStatus = NVME98_TRIM_ST_IO_ERR;
                return;
            }
        }
#else
        if (e->Win98PrefetchVa != NULL && e->Win98PrefetchPages >= 3u) {
            nvme98_dsm_batch_t *batchPtr = (nvme98_dsm_batch_t *)(PVOID)(e->Win98PrefetchVa + 4096u);
            nvme_dsm_range_t *outRanges = (nvme_dsm_range_t *)(PVOID)(e->Win98PrefetchVa + 8192u);
            ScsiPortMoveMemory(batchPtr, (PVOID)(ULONG_PTR)dataBuf, 32u + count * 16u);
            for (i = 0u; i < count; i++) {
                uint64_t slba = batchPtr->ranges[i].slba;
                uint32_t nlb  = batchPtr->ranges[i].nlb;
                if (nlb == 0u ||
                    slba < e->TrimVerifiedDataStartLba ||
                    slba >= e->TrimVerifiedPartEndLba ||
                    (uint64_t)nlb > e->TrimVerifiedPartEndLba - slba) {
                    NvmeDiscardWin98Prefetch(e);
                    e->TrimLastBatchStatus = NVME98_TRIM_ST_BOUNDS_ERR;
                    return;
                }
                if (e->TrimAnchorValid &&
                    slba < e->TrimAnchorPhysLba + (ULONGLONG)e->TrimAnchorBlks &&
                    slba + (uint64_t)nlb > e->TrimAnchorPhysLba) {
                    NvmeDiscardWin98Prefetch(e);
                    e->TrimLastBatchStatus = NVME98_TRIM_ST_BOUNDS_ERR;
                    return;
                }
                if (e->TrimAnchorDirBlks > 0u &&
                    slba < e->TrimAnchorDirLba + (ULONGLONG)e->TrimAnchorDirBlks &&
                    slba + (uint64_t)nlb > e->TrimAnchorDirLba) {
                    NvmeDiscardWin98Prefetch(e);
                    e->TrimLastBatchStatus = NVME98_TRIM_ST_BOUNDS_ERR;
                    return;
                }
                outRanges[i].cattr = 0u;
                outRanges[i].nlb   = nlb;
                outRanges[i].slba  = slba;
                trimmedBlks += nlb;
            }
            if (nvme_deallocate_ranges_sync(&e->Dev, outRanges, count) != NVME_OK) {
                NvmeDiscardWin98Prefetch(e);
                e->TrimLastBatchStatus = NVME98_TRIM_ST_IO_ERR;
                return;
            }
            NvmeDiscardWin98Prefetch(e);
        } else {
            /* Low-memory fallback: validate & submit in 16-range stack slices */
            nvme_dsm_range_t smallRanges[16];
            const UCHAR *srcRng = (const UCHAR *)dataBuf + 32u;
            uint32_t done = 0u;
            while (done < count) {
                uint32_t slice = (count - done > 16u) ? 16u : (count - done);
                ScsiPortMoveMemory(smallRanges, (PVOID)(ULONG_PTR)(srcRng + done * 16u), slice * 16u);
                for (i = 0u; i < slice; i++) {
                    uint64_t slba = smallRanges[i].slba;
                    uint32_t nlb  = smallRanges[i].nlb;
                    if (nlb == 0u ||
                        slba < e->TrimVerifiedDataStartLba ||
                        slba >= e->TrimVerifiedPartEndLba ||
                        (uint64_t)nlb > e->TrimVerifiedPartEndLba - slba ||
                        (e->TrimAnchorValid &&
                         slba < e->TrimAnchorPhysLba + (ULONGLONG)e->TrimAnchorBlks &&
                         slba + (uint64_t)nlb > e->TrimAnchorPhysLba) ||
                        (e->TrimAnchorDirBlks > 0u &&
                         slba < e->TrimAnchorDirLba + (ULONGLONG)e->TrimAnchorDirBlks &&
                         slba + (uint64_t)nlb > e->TrimAnchorDirLba)) {
                        e->TrimLastBatchStatus = NVME98_TRIM_ST_BOUNDS_ERR;
                        return;
                    }
                    smallRanges[i].cattr = 0u;
                    trimmedBlks += nlb;
                }
                if (nvme_deallocate_ranges_sync(&e->Dev, smallRanges, slice) != NVME_OK) {
                    e->TrimLastBatchStatus = NVME98_TRIM_ST_IO_ERR;
                    return;
                }
                done += slice;
            }
        }
#endif

        e->TrimLastBatchStatus = NVME98_TRIM_ST_OK;
        e->TrimLastBatchVal    = trimmedBlks;
        e->TrimLastBatchAux    = e->TrimWriteGen;
    }
}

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

        pa = ScsiPortGetPhysicalAddress(HwDeviceExtension, Srb, va, &segLen);
#ifdef WIN2K
        phys64 = ((uint64_t)(ULONG)pa.HighPart << 32) | (uint64_t)(ULONG)pa.LowPart;
#else
        phys64 = (uint64_t)ScsiPortConvertPhysicalAddressToUlong(pa);
#endif
        if (phys64 == 0u || segLen == 0u) return FALSE;
        if (segLen > remaining) segLen = remaining;

        /* Coalesce physically contiguous fragments so adjacent sub-page SGDs
         * merge cleanly into 4 KiB-aligned NVMe PRP segments. */
        if (count > 0u &&
            sg[count - 1u].phys_addr + (uint64_t)sg[count - 1u].len == phys64 &&
            sg[count - 1u].len <= (0xFFFFFFFFu - segLen)) {
            sg[count - 1u].len += segLen;
        } else {
            if (count >= maxEntries) return FALSE;
            sg[count].phys_addr = phys64;
            sg[count].len = segLen;
            count++;
        }
        va += segLen;
        remaining -= segLen;
    }

    *countOut = count;
    return (count > 0u) ? TRUE : FALSE;
}

#ifndef WIN2K
/*
 * Copy `copyBytes` from WB-cached `src` directly into the SRB's physical SG
 * pages at byte offset `dstSkipBytes` using our verified 1-page WB FastMapPte
 * (`rep movsl`, ~5+ GB/s), bypassing Win98 SCSIPORT.PDR's ~174 MB/s software
 * `ScsiPortReadRegisterBufferUchar` SGD-translation bottleneck.
 */
static BOOLEAN NvmeWin98FastCopyToSg(
    PNVME_DEV_EXT e,
    const nvme_sg_entry_t *sg,
    ULONG sgCount,
    ULONG dstSkipBytes,
    const UCHAR *src,
    ULONG copyBytes)
{
    ULONG i, fl;

    if (!e->FastMapVa || !e->FastMapPte || !sg || sgCount == 0u) {
        return FALSE;
    }
    if (copyBytes == 0u) return TRUE;

    for (i = 0u; i < sgCount && copyBytes > 0u; i++) {
        ULONG segLen = sg[i].len;
        ULONG segOff;

        if (dstSkipBytes >= segLen) {
            dstSkipBytes -= segLen;
            continue;
        }
        segOff = dstSkipBytes;
        dstSkipBytes = 0u;

        while (segOff < segLen && copyBytes > 0u) {
            uint64_t curPhys = sg[i].phys_addr + (uint64_t)segOff;
            ULONG pageFrame, pageOff, pageAvail, segAvail, chunk;

            if (curPhys > 0xFFFFF000ULL) {
                fl = NvmeIrqSave();
                *e->FastMapPte = e->FastMapOrigPte;
                NvmeInvlpg(e->FastMapVa);
                NvmeIrqRestore(fl);
                return FALSE;
            }
            pageFrame = (ULONG)curPhys & 0xFFFFF000u;
            pageOff = (ULONG)curPhys & 0xFFFu;
            pageAvail = NVME_PAGE_SIZE - pageOff;
            segAvail = segLen - segOff;
            chunk = (segAvail < pageAvail) ? segAvail : pageAvail;
            if (chunk > copyBytes) chunk = copyBytes;

            fl = NvmeIrqSave();
            *e->FastMapPte = pageFrame | 0x03u; /* P | RW | WB (PCD=0, PWT=0) */
            NvmeInvlpg(e->FastMapVa);
            NvmeFastCopyBytes(e->FastMapVa + pageOff, src, chunk);
            NvmeIrqRestore(fl);

            src += chunk;
            segOff += chunk;
            copyBytes -= chunk;
        }
    }

    fl = NvmeIrqSave();
    *e->FastMapPte = e->FastMapOrigPte;
    NvmeInvlpg(e->FastMapVa);
    NvmeIrqRestore(fl);
    return (copyBytes == 0u) ? TRUE : FALSE;
}

static VOID NvmeWin98CopyToSrb(
    PVOID HwDeviceExtension,
    PNVME_DEV_EXT e,
    PSCSI_REQUEST_BLOCK Srb,
    ULONG totalSrbBytes,
    BOOLEAN *ioSgReady,
    ULONG *ioSgCount,
    ULONG dstOffBytes,
    const UCHAR *src,
    ULONG copyBytes)
{
    ULONGLONG t0;
    if (copyBytes == 0u) return;
    t0 = NvmeRdtsc();
    if (e->FastMapPte != NULL) {
        if (!(*ioSgReady)) {
            *ioSgReady = NvmeBuildSgList(HwDeviceExtension, Srb, totalSrbBytes,
                                         e->SgBuf, NVME_MAX_PHYS_BREAKS + 4u, ioSgCount);
        }
        if (*ioSgReady &&
            NvmeWin98FastCopyToSg(e, e->SgBuf, *ioSgCount, dstOffBytes, src, copyBytes)) {
            e->Prof.read_fast_copy++;
            e->Prof.tsc_read_copy_k += (uint32_t)((NvmeRdtsc() - t0) >> 10);
            return;
        }
    }
    e->Prof.read_slow_copy++;
    ScsiPortReadRegisterBufferUchar((PUCHAR)src,
                                    (PUCHAR)Srb->DataBuffer + dstOffBytes,
                                    copyBytes);
    e->Prof.tsc_read_copy_k += (uint32_t)((NvmeRdtsc() - t0) >> 10);
}

static BOOLEAN NvmeWin98FastCopyFromSg(
    PNVME_DEV_EXT e,
    const nvme_sg_entry_t *sg,
    ULONG sgCount,
    UCHAR *dst,
    ULONG copyBytes)
{
    ULONG i, fl;

    if (!e->FastMapVa || !e->FastMapPte || !sg || sgCount == 0u) {
        return FALSE;
    }
    if (copyBytes == 0u) return TRUE;

    for (i = 0u; i < sgCount && copyBytes > 0u; i++) {
        ULONG segLen = sg[i].len;
        ULONG segOff = 0u;

        while (segOff < segLen && copyBytes > 0u) {
            uint64_t curPhys = sg[i].phys_addr + (uint64_t)segOff;
            ULONG pageFrame, pageOff, pageAvail, segAvail, chunk;

            if (curPhys > 0xFFFFF000ULL) {
                fl = NvmeIrqSave();
                *e->FastMapPte = e->FastMapOrigPte;
                NvmeInvlpg(e->FastMapVa);
                NvmeIrqRestore(fl);
                return FALSE;
            }
            pageFrame = (ULONG)curPhys & 0xFFFFF000u;
            pageOff = (ULONG)curPhys & 0xFFFu;
            pageAvail = NVME_PAGE_SIZE - pageOff;
            segAvail = segLen - segOff;
            chunk = (segAvail < pageAvail) ? segAvail : pageAvail;
            if (chunk > copyBytes) chunk = copyBytes;

            fl = NvmeIrqSave();
            *e->FastMapPte = pageFrame | 0x03u;
            NvmeInvlpg(e->FastMapVa);
            NvmeFastCopyBytes(dst, e->FastMapVa + pageOff, chunk);
            NvmeIrqRestore(fl);

            dst += chunk;
            segOff += chunk;
            copyBytes -= chunk;
        }
    }

    fl = NvmeIrqSave();
    *e->FastMapPte = e->FastMapOrigPte;
    NvmeInvlpg(e->FastMapVa);
    NvmeIrqRestore(fl);
    return (copyBytes == 0u) ? TRUE : FALSE;
}

static VOID NvmeWin98CopyFromSrb(
    PVOID HwDeviceExtension,
    PNVME_DEV_EXT e,
    PSCSI_REQUEST_BLOCK Srb,
    UCHAR *dst,
    ULONG copyBytes)
{
    ULONG sgCnt = 0u;
    if (copyBytes == 0u) return;
    if (NvmeBuildSgList(HwDeviceExtension, Srb, copyBytes,
                        e->SgBuf, NVME_MAX_PHYS_BREAKS + 4u, &sgCnt)) {
        if (e->FastMapPte != NULL &&
            NvmeWin98FastCopyFromSg(e, e->SgBuf, sgCnt, dst, copyBytes)) {
            return;
        }
        {
            ULONG i, rem = copyBytes;
            UCHAR *out = dst;
            for (i = 0u; i < sgCnt && rem > 0u; i++) {
                ULONG segLen = e->SgBuf[i].len;
                ULONG segOff = 0u;
                while (segOff < segLen && rem > 0u) {
                    uint64_t curPhys = e->SgBuf[i].phys_addr + (uint64_t)segOff;
                    ULONG pageOff = (ULONG)curPhys & 0xFFFu;
                    ULONG pageAvail = NVME_PAGE_SIZE - pageOff;
                    ULONG segAvail = segLen - segOff;
                    ULONG chunk = (segAvail < pageAvail) ? segAvail : pageAvail;
                    PUCHAR mapped;
                    if (curPhys > 0xFFFFF000ULL) {
                        rem = 0xFFFFFFFFu;
                        break;
                    }
                    if (chunk > rem) chunk = rem;
                    mapped = (PUCHAR)NvmeMapPhysLinear(e, (ULONG)curPhys & 0xFFFFF000u, NVME_PAGE_SIZE);
                    if (!mapped) {
                        rem = 0xFFFFFFFFu;
                        break;
                    }
                    NvmeFastCopyBytes(out, mapped + pageOff, chunk);
                    out += chunk;
                    segOff += chunk;
                    rem -= chunk;
                }
                if (rem == 0xFFFFFFFFu) break;
            }
            if (rem == 0u) {
                return;
            }
        }
    }
    ScsiPortWriteRegisterBufferUchar(dst, (PUCHAR)Srb->DataBuffer, copyBytes);
}

static VOID NvmeWin98WriteLe32(UCHAR *p, uint32_t v) {
    p[0] = (UCHAR)(v & 0xFFu);
    p[1] = (UCHAR)((v >> 8) & 0xFFu);
    p[2] = (UCHAR)((v >> 16) & 0xFFu);
    p[3] = (UCHAR)((v >> 24) & 0xFFu);
}

/*
 * Zero-VMM / Zero-VCACHE Win98 & WinMe Ring-0 Mailbox Response Delivery (v3):
 * VMM `_RegOpenKey` / `_RegSetValueEx` are pageable app-time services that fail
 * inside IOS `HwStartIo`, and Win9x/Me `VFAT.VXD` routes both `ReadFile` and
 * `INT 21h AX=7305h` reads through `VCACHE.VXD`.
 * Instead, `inst98.exe` allocates a locked 4 KiB page in Win9x/Me's global shared
 * arena (`0x80000000..0xBFFFFFFF`, mapped identically across all contexts), stamps
 * a 24-byte session canary (`"NV98RESP_CANARY!"` + `respTag`), and passes its
 * linear address in the arming write. `nvme98.mpd` walks `CR3 -> PDE -> PTE` in
 * pure x86 hardware via `FastMapPte` (zero `int 20h` VMM calls, zero page-fault
 * risk), verifies the 24-byte canary inside the physical frame, and writes the
 * 264-byte `"NMR3"` response straight to physical RAM.
 */
static VOID NvmeWin98DeliverMboxResp(PNVME_DEV_EXT e, ULONG respLin, ULONG respTag) {
    static const UCHAR kCanary[16] = {
        'N','V','9','8','R','E','S','P','_','C','A','N','A','R','Y','!'
    };
    ULONG k;

    if (respLin < 0x00400000u || respLin >= 0xC0000000u || (respLin & 0xFFFu) != 0u) {
        return;
    }

    if (e->FastMapVa != NULL && e->FastMapPte != NULL) {
        ULONG fl = NvmeIrqSave();
        ULONG cr3Phys = NvmeReadCr3() & 0xFFFFF000u;
        ULONG pde, pte = 0u;

        if (cr3Phys != 0u) {
            *e->FastMapPte = cr3Phys | 0x03u;
            NvmeInvlpg(e->FastMapVa);
            pde = ((volatile ULONG *)(PVOID)e->FastMapVa)[respLin >> 22];
            if ((pde & 0x01u) != 0u) {
                if ((pde & 0x80u) != 0u) {
                    pte = ((pde & 0xFFC00000u) | (respLin & 0x003FF000u)) | (pde & 0x7Fu);
                } else if ((pde & 0xFFFFF000u) != 0u) {
                    *e->FastMapPte = (pde & 0xFFFFF000u) | 0x03u;
                    NvmeInvlpg(e->FastMapVa);
                    pte = ((volatile ULONG *)(PVOID)e->FastMapVa)[(respLin >> 12) & 0x3FFu];
                }
            }
            if ((pte & 0x03u) == 0x03u && (pte & 0xFFFFF000u) != 0u) {
                BOOLEAN match = TRUE;
                *e->FastMapPte = (pte & 0xFFFFF000u) | 0x03u;
                NvmeInvlpg(e->FastMapVa);
                for (k = 0u; k < 16u; k++) {
                    if (e->FastMapVa[k] != kCanary[k]) {
                        match = FALSE;
                        break;
                    }
                }
                if (match &&
                    fat_trim_rd32(e->FastMapVa + 16u) == respTag &&
                    fat_trim_rd32(e->FastMapVa + 20u) == (respTag ^ 0xA55A5AA5u)) {
                    NvmeWin98WriteLe32(e->FastMapVa + 0u, 0x33524D4Eu); /* "NMR3" */
                    NvmeWin98WriteLe32(e->FastMapVa + 4u, respTag);
                    NvmeFastCopyBytes(e->FastMapVa + 8u, e->TrimMailboxResp, 256u);
                }
            }
        }
        *e->FastMapPte = e->FastMapOrigPte;
        NvmeInvlpg(e->FastMapVa);
        NvmeIrqRestore(fl);
        return;
    }

    /* Fallback when FastMapPte is unavailable */
    {
        ULONG pte = 0u;
        PUCHAR dst;
        if (!NvmeWin98CopyPageTable(e, respLin >> 12, &pte) ||
            (pte & 0x03u) != 0x03u || (pte & 0xFFFFF000u) == 0u) {
            return;
        }
        dst = (PUCHAR)NvmeMapPhysLinear(e, pte & 0xFFFFF000u, NVME_PAGE_SIZE);
        if (!dst) {
            return;
        }
        for (k = 0u; k < 16u; k++) {
            if (dst[k] != kCanary[k]) {
                return;
            }
        }
        if (fat_trim_rd32(dst + 16u) == respTag &&
            fat_trim_rd32(dst + 20u) == (respTag ^ 0xA55A5AA5u)) {
            NvmeWin98WriteLe32(dst + 0u, 0x33524D4Eu);
            NvmeWin98WriteLe32(dst + 4u, respTag);
            NvmeFastCopyBytes(dst + 8u, e->TrimMailboxResp, 256u);
        }
    }
}

static VOID NvmeWin98PopulateMboxArmResp(
    PNVME_DEV_EXT e,
    ULONGLONG lba,
    ULONG clientCookie,
    ULONG respLin)
{
    ULONG k, pageBlks, nonce, st;

    NvmeWin98ClearTrimSession(e);
    pageBlks = (e->Dev.lba_shift <= 12u) ? (1u << (12u - e->Dev.lba_shift)) : 1u;
    nonce = (e->TrimWriteGen + clientCookie + 0x9E3779B9u) ^ (ULONG)NvmeRdtsc();
    if (nonce == 0u) nonce = 0x52454231u;

    e->TrimCaptureNonce   = nonce;
    e->TrimAnchorValid    = TRUE;
    e->TrimAnchorPhysLba  = lba;
    e->TrimAnchorBlks     = pageBlks;
    e->TrimMailboxActive  = TRUE;
    e->TrimMailboxRespLin = respLin;
    e->TrimMailboxLba     = lba;

    for (k = 0u; k < sizeof(e->TrimMailboxResp); k++) {
        e->TrimMailboxResp[k] = 0u;
    }
    st = e->Dev.dsm_supported ? NVME98_TRIM_ST_OK : NVME98_TRIM_ST_NO_DSM;
    NvmeWin98WriteLe32(e->TrimMailboxResp + 0u,  NVME98_PROF_MAGIC);
    NvmeWin98WriteLe32(e->TrimMailboxResp + 4u,  st);
    NvmeWin98WriteLe32(e->TrimMailboxResp + 8u,  nonce);
    NvmeWin98WriteLe32(e->TrimMailboxResp + 12u, (uint32_t)(lba & 0xFFFFFFFFULL));
    NvmeWin98WriteLe32(e->TrimMailboxResp + 16u, (uint32_t)(lba >> 32));
    NvmeWin98WriteLe32(e->TrimMailboxResp + 20u, (uint32_t)e->Dev.lba_shift);
    NvmeWin98WriteLe32(e->TrimMailboxResp + 24u, e->TrimWriteGen);
    NvmeWin98WriteLe32(e->TrimMailboxResp + 28u, clientCookie);
    e->TrimMailboxRespLen = 32u;
    if (respLin != 0u) {
        NvmeWin98DeliverMboxResp(e, respLin, clientCookie);
    }
}

static VOID NvmeWin98CheckArmOnWrite(
    PVOID HwDeviceExtension,
    PNVME_DEV_EXT e,
    PSCSI_REQUEST_BLOCK Srb,
    ULONGLONG lba)
{
    static const UCHAR kArmSig[16] = {
        'N','V','9','8','M','B','O','X','_','A','R','M','_','V','1','!'
    };
    UCHAR hdr28[28];
    ULONG segLen = 0u, phys, pageOff, k, cookie, respLin, chk;
    SCSI_PHYSICAL_ADDRESS pa;
    BOOLEAN gotHdr = FALSE;

    if (lba < 63ULL || !Srb->DataBuffer) {
        return;
    }
    /* Win9x/Me SCSIPORT.PDR with ScatterGather=TRUE passes an unmapped SGD
     * offset token in Srb->DataBuffer: translate via ScsiPortGetPhysicalAddress
     * + FastMapPte rather than ScsiPortWriteRegisterBufferUchar! */
    pa = ScsiPortGetPhysicalAddress(HwDeviceExtension, Srb, Srb->DataBuffer, &segLen);
    phys = ScsiPortConvertPhysicalAddressToUlong(pa);
    if (phys == 0u || phys > 0xFFFFF000u || segLen < 4u) {
        return;
    }
    pageOff = phys & 0xFFFu;
    for (k = 0u; k < sizeof(hdr28); k++) {
        hdr28[k] = 0u;
    }

    if (e->FastMapVa != NULL && e->FastMapPte != NULL && pageOff <= (NVME_PAGE_SIZE - 4u)) {
        ULONG fl = NvmeIrqSave();
        BOOLEAN sigMatch = FALSE;
        *e->FastMapPte = (phys & 0xFFFFF000u) | 0x03u;
        NvmeInvlpg(e->FastMapVa);
        if (e->FastMapVa[pageOff + 0u] == 'N' &&
            e->FastMapVa[pageOff + 1u] == 'V' &&
            e->FastMapVa[pageOff + 2u] == '9' &&
            e->FastMapVa[pageOff + 3u] == '8') {
            sigMatch = TRUE;
            if (segLen >= sizeof(hdr28) && pageOff <= (NVME_PAGE_SIZE - (ULONG)sizeof(hdr28))) {
                for (k = 0u; k < sizeof(hdr28); k++) {
                    hdr28[k] = e->FastMapVa[pageOff + k];
                }
                gotHdr = TRUE;
            }
        }
        *e->FastMapPte = e->FastMapOrigPte;
        NvmeInvlpg(e->FastMapVa);
        NvmeIrqRestore(fl);
        if (!sigMatch) {
            return;
        }
    }

    if (!gotHdr) {
        NvmeWin98CopyFromSrb(HwDeviceExtension, e, Srb, hdr28, sizeof(hdr28));
    }

    for (k = 0u; k < 16u; k++) {
        if (hdr28[k] != kArmSig[k]) {
            return;
        }
    }
    cookie  = fat_trim_rd32(hdr28 + 16u);
    respLin = fat_trim_rd32(hdr28 + 20u);
    chk     = fat_trim_rd32(hdr28 + 24u);
    if ((cookie ^ respLin ^ 0x52454233u) != chk) {
        respLin = 0u;
    }
    NvmeWin98PopulateMboxArmResp(e, lba, cookie, respLin);
}

static BOOLEAN NvmeWin98TryArmMailboxOnRead(
    PVOID HwDeviceExtension,
    PNVME_DEV_EXT e,
    PSCSI_REQUEST_BLOCK Srb,
    ULONGLONG lba)
{
    static const UCHAR kArmSig[16] = {
        'N','V','9','8','M','B','O','X','_','A','R','M','_','V','1','!'
    };
    ULONG slot, k;
    nvme_sg_entry_t sg;
    BOOLEAN sgReady = FALSE;
    ULONG sgCount = 0u;

    for (slot = 0u; slot < NVME_WIN98_MBOX_CANDS; slot++) {
        if (e->MboxCandLba[slot] == lba && lba != 0ULL) {
            e->MboxCandReads[slot]++;
            if (e->MboxCandReads[slot] < 1u) {
                return FALSE;
            }
            e->MboxCandLba[slot] = 0ULL;
            e->MboxCandReads[slot] = 0u;

            if (!e->Dev.scratch_va || e->Dev.scratch_phys == 0u || lba < 63ULL) {
                return FALSE;
            }
            NvmeInvalidateWin98Prefetch(e);
            if (e->Dev.vwc_present && e->DirtyWriteSectors > 0u) {
                (void)nvme_flush_sync(&e->Dev);
                e->DirtyWriteSectors = 0u;
                e->Prof.flush_count++;
            }
            sg.phys_addr = e->Dev.scratch_phys;
            sg.len = e->Dev.block_size;
            for (k = 0u; k < 32u; k++) e->Dev.scratch_va[k] = 0u;
            if (nvme_rw_sg_sync(&e->Dev, 0, lba, 1u, &sg, 1u) != NVME_OK) {
                return FALSE;
            }
            for (k = 0u; k < 16u; k++) {
                if (e->Dev.scratch_va[k] != kArmSig[k]) {
                    return FALSE;
                }
            }

            NvmeWin98PopulateMboxArmResp(e, lba, fat_trim_rd32(e->Dev.scratch_va + 16u), 0u);
            NvmeWin98CopyToSrb(HwDeviceExtension, e, Srb, 4096u,
                               &sgReady, &sgCount, 0u,
                               e->TrimMailboxResp, sizeof(e->TrimMailboxResp));
            NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN NvmeWin98HandleMailboxIo(
    PVOID HwDeviceExtension,
    PNVME_DEV_EXT e,
    PSCSI_REQUEST_BLOCK Srb,
    BOOLEAN isWrite,
    ULONG totalBytes)
{
    static const UCHAR kCmdSig[12] = {
        'N','V','9','8','M','B','O','X','_','C','M','D'
    };
    BOOLEAN sgReady = FALSE;
    ULONG sgCount = 0u, cmdSeq, copyLen, respLin, k;
    PUCHAR pageBuf;
    UCHAR op, subOp;

    if (!isWrite) {
        NvmeWin98CopyToSrb(HwDeviceExtension, e, Srb, totalBytes,
                           &sgReady, &sgCount, 0u,
                           e->TrimMailboxResp, sizeof(e->TrimMailboxResp));
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
        return TRUE;
    }

    NvmeInvalidateWin98Prefetch(e);
    pageBuf = (e->Win98PrefetchVa != NULL && e->Win98PrefetchPages >= 1u)
              ? e->Win98PrefetchVa
              : e->Dev.scratch_va;
    if (!pageBuf) {
        e->TrimMailboxActive = FALSE;
        e->TrimMailboxRespLin = 0u;
        e->TrimMailboxLba = 0ULL;
        return FALSE;
    }

    copyLen = (totalBytes < 4096u) ? totalBytes : 4096u;
    for (k = 0u; k < 4096u; k++) {
        pageBuf[k] = 0u;
    }
    NvmeWin98CopyFromSrb(HwDeviceExtension, e, Srb, pageBuf, copyLen);
    for (k = 0u; k < 12u; k++) {
        if (pageBuf[k] != kCmdSig[k]) {
            /* Unexpected or re-arming write to mailbox LBA: disarm and pass through */
            e->TrimMailboxActive = FALSE;
            e->TrimMailboxRespLin = 0u;
            e->TrimMailboxLba = 0ULL;
            NvmeWin98ClearTrimSession(e);
            return FALSE;
        }
    }

    op      = pageBuf[12];
    subOp   = pageBuf[13];
    cmdSeq  = (ULONG)pageBuf[14] | ((ULONG)pageBuf[15] << 8);
    respLin = e->TrimMailboxRespLin;
    for (k = 0u; k < sizeof(e->TrimMailboxResp); k++) {
        e->TrimMailboxResp[k] = 0u;
    }

    if (op == 0x52u) {
        NvmeWin98RunRawReadProbe(e);
        NvmeWin98PopulateProfMeta(e);
        ScsiPortMoveMemory(e->TrimMailboxResp, &e->Prof, sizeof(nvme98_prof_t));
        e->TrimMailboxRespLen = sizeof(nvme98_prof_t);
        if (subOp == 0x01u) {
            NvmeWin98ResetProf(e);
        }
    } else if (op == 0x55u) {
        NvmeWin98RunTrimCaptureOp(e, subOp, e->TrimMailboxResp);
        e->TrimMailboxRespLen = 16u;
        if (subOp == 0x00u) {
            e->TrimMailboxActive = FALSE;
            e->TrimMailboxRespLin = 0u;
            e->TrimMailboxLba = 0ULL;
        }
    } else if (op == 0x3Bu) {
        NvmeWin98RunDsmWriteBufferOp(e, subOp, pageBuf + 16u, 4080u);
        NvmeWin98RunTrimCaptureOp(e, 0x04u, e->TrimMailboxResp);
        e->TrimMailboxRespLen = 16u;
    } else {
        NvmeWin98WriteLe32(e->TrimMailboxResp + 0u, NVME98_PROF_MAGIC);
        NvmeWin98WriteLe32(e->TrimMailboxResp + 4u, NVME98_TRIM_ST_BAD_PARAM);
        e->TrimMailboxRespLen = 16u;
    }

    if (respLin != 0u) {
        NvmeWin98DeliverMboxResp(e, respLin, 0x4D520000u | cmdSeq);
    }
    NvmeDiscardWin98Prefetch(e);
    NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
    return TRUE;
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
    ConfigInfo->CachesData = TRUE;
    ConfigInfo->AlignmentMask = 0x3u; /* NVMe PRP1 requires DWORD alignment */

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
            totalPages = NVME_MINIPORT_MID_PAGES;
            uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, NVME_DMA_UNCACHED_MID_BYTES);
        }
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

            {
                ULONG corePages = (totalPages >= 7u) ? 6u : 5u;
                e->Win98BouncePages = totalPages - corePages;
                for (p = 0u; p < e->Win98BouncePages; p++) {
                    e->Win98BounceSg[p].phys_addr = pagePa[corePages + p];
                    e->Win98BounceSg[p].len = NVME_PAGE_SIZE;
                }
                /* Enable Write-Back caching on IOCQ (page 3) and bounce pages
                 * while keeping ASQ/ACQ/IOSQ and PRP list pages (4..5) uncached. */
                NvmeEnableWin98BounceWb(e, &pageVa[3], &pagePa[3], 1u);
                e->Win98IocqWb = 1u;
                NvmeEnableWin98BounceWb(e, &pageVa[corePages], &pagePa[corePages], e->Win98BouncePages);

                nvme_attach_dma_pages(&e->Dev,
                                      pageVa[0], pagePa[0],
                                      pageVa[1], pagePa[1],
                                      pageVa[2], pagePa[2],
                                      pageVa[3], pagePa[3],
                                      pageVa[corePages], pagePa[corePages],
                                      pageVa[4], pagePa[4],
                                      NVME_PRP_LIST_MAX);
                if (corePages >= 6u) {
                    nvme_attach_second_prp_page(&e->Dev, pageVa[5], pagePa[5]);
                }

                NvmeDiscardWin98Prefetch(e);
                NvmeWin98InitPrefetchPool(e);
            }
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
    NvmeDiscardWin98Prefetch(e);
    (void)nvme_init(&e->Dev, 0);
#endif
}

static VOID NvmeEnsureReadyAfterShutdown(PNVME_DEV_EXT e) {
    if (e->WasShutdown && !e->Dev.ready) {
        e->WasShutdown = FALSE;
#ifdef WIN2K
        (void)nvme_init(&e->Dev, 1);
#else
        NvmeDiscardWin98Prefetch(e);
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
    NvmeDiscardWin98Prefetch(e);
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
     * Win98 SE:
     *   1. Read-ahead fast path: 2 MiB WB-cached VMM sequential prefetcher
     *      collapses VFAT 4 KiB..64 KiB cluster/read-ahead SRBs into 2 MiB
     *      single-doorbell QD=16 NVMe DMA bursts on an idle submission queue
     *      and serves hits via FastMapPte rep movsl (~3.6+ GB/s).
     *      4 KiB random reads keep SeqStreak == 1 and do zero prefetching.
     *   2. Zero-copy SG DMA path: synchronous polled PRP1/PRP2 + 4 KiB PRP list
     *      DMA directly into the locked SRB physical pages (up to 512 KiB per SRB).
     *   3. Fallback path (non-4K interior IORF_SCATTER_GATHER SGDs): WB-cached
     *      multi-page bounce I/O via ScsiPortRead/WriteRegisterBufferUchar.
     */
    if (!Srb->DataBuffer) {
        NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
        return TRUE;
    }
    {
        ULONG doneBlks = 0u;
        ULONG totalBytes = blocks << e->Dev.lba_shift;
        ULONG sgCount = 0u;
        BOOLEAN sgReady = FALSE;
        BOOLEAN sgBuiltOk = FALSE;
        ULONGLONG tscStart = NvmeRdtsc();

        if (e->TrimMailboxActive && lba == e->TrimMailboxLba &&
            totalBytes >= 512u && totalBytes <= 65536u) {
            if (NvmeWin98HandleMailboxIo(HwDeviceExtension, e, Srb, isWrite, totalBytes)) {
                return TRUE;
            }
        }

        if (isWrite) {
            e->Prof.write_srbs++;
            e->Prof.write_sectors += blocks;
            e->DirtyWriteSectors += blocks;
            NvmeRecordTrimWrite(e, lba, blocks, totalBytes);
            if (totalBytes >= 512u && totalBytes <= 65536u) {
                ULONG mSlot;
                BOOLEAN updated = FALSE;
                for (mSlot = 0u; mSlot < NVME_WIN98_MBOX_CANDS; mSlot++) {
                    if (e->MboxCandLba[mSlot] == lba) {
                        e->MboxCandReads[mSlot] = 0u;
                        updated = TRUE;
                        break;
                    }
                }
                if (!updated) {
                    mSlot = e->MboxCandNext & (NVME_WIN98_MBOX_CANDS - 1u);
                    e->MboxCandLba[mSlot] = lba;
                    e->MboxCandReads[mSlot] = 0u;
                    e->MboxCandNext = (mSlot + 1u) & (NVME_WIN98_MBOX_CANDS - 1u);
                }
                NvmeWin98CheckArmOnWrite(HwDeviceExtension, e, Srb, lba);
            }
            if (totalBytes >= 16384u) {
                ULONG want16mBlks = 16777216u >> e->Dev.lba_shift;
                if (e->CanaryRunBlocks > 0u &&
                    lba == e->CanaryRunStartLba + (ULONGLONG)e->CanaryRunBlocks) {
                    e->CanaryRunBlocks += blocks;
                } else {
                    e->CanaryRunStartLba = lba;
                    e->CanaryRunBlocks = blocks;
                }
                if (e->CanaryRunBlocks >= want16mBlks) {
                    e->CanaryLatchLba = e->CanaryRunStartLba;
                    e->CanaryLatchBlocks = want16mBlks;
                }
            }
            if (e->Prof.write_min_blks == 0u || blocks < e->Prof.write_min_blks) {
                e->Prof.write_min_blks = blocks;
            }
            if (blocks > e->Prof.write_max_blks) {
                e->Prof.write_max_blks = blocks;
            }
            NvmeWin98ProfBucket(e->Prof.hist_write, totalBytes);
            NvmeInvalidateWin98Prefetch(e);
        } else {
            /* Win98 SCSIPORT/DISKTSD never sends SRB_FUNCTION_FLUSH on CloseHandle
             * or FlushFileBuffers: commit >=2 MiB of dirty VWC data once before
             * starting a large sequential read stream so SM2260 reads clean SLC
             * pages instead of snooping thousands of dirty 4K write-buffer entries. */
            if (totalBytes >= 32768u && e->DirtyWriteSectors >= 4096u && e->Dev.vwc_present) {
                NvmeWin98WaitPrefetchTarget(e, NVME_WIN98_PF_MAX_RING);
                (void)nvme_flush_sync(&e->Dev);
                e->DirtyWriteSectors = 0u;
                e->Prof.flush_count++;
            }
            e->Prof.read_srbs++;
            e->Prof.read_sectors += blocks;
            if (e->Prof.read_min_blks == 0u || blocks < e->Prof.read_min_blks) {
                e->Prof.read_min_blks = blocks;
            }
            if (blocks > e->Prof.read_max_blks) {
                e->Prof.read_max_blks = blocks;
            }
            NvmeWin98ProfBucket(e->Prof.hist_read, totalBytes);
            if (totalBytes == 4096u &&
                NvmeWin98TryArmMailboxOnRead(HwDeviceExtension, e, Srb, lba)) {
                return TRUE;
            }

            /* Opportunistically harvest any finished background prefetch CQEs */
            NvmeWin98PollAsyncPrefetch(e, TRUE);

            /* 1a. Full 8-Way Ring prefetch cache hit (ready or in-flight) */
            if (e->Win98PrefetchVa != NULL) {
                ULONG ringCnt = (e->PfRingCount > 0u) ? e->PfRingCount : 4u;
                ULONG bufPages = e->Win98PrefetchPages / ringCnt;
                if (bufPages > 0u) {
                    ULONG bufBytes = bufPages * NVME_PAGE_SIZE;
                    ULONG b;
                    for (b = 0u; b < ringCnt; b++) {
                        if ((e->PfBufState[b] == PF_BUF_READY || e->PfBufState[b] == PF_BUF_INFLIGHT) &&
                            lba >= e->PfBufLba[b] && blocks <= e->PfBufBlocks[b] &&
                            (lba - e->PfBufLba[b]) <= (ULONGLONG)(e->PfBufBlocks[b] - blocks)) {
                            if (e->PfBufState[b] == PF_BUF_INFLIGHT) {
                                NvmeWin98WaitPrefetchTarget(e, b);
                            }
                            if (e->PfBufState[b] == PF_BUF_READY) {
                                PUCHAR bufVa = e->Win98PrefetchVa + b * bufBytes;
                                ULONG pfOffBytes = (ULONG)(lba - e->PfBufLba[b]) << e->Dev.lba_shift;
                                ULONG streak = NvmeWin98TrackSeqRead(e, lba, blocks, totalBytes);
                                e->Prof.read_pf_hits++;
                                NvmeWin98ProfTraceRead(e, lba, blocks, 1u);
                                NvmeWin98MaybeLaunchLookahead(e, b, totalBytes, streak);
                                NvmeWin98CopyToSrb(HwDeviceExtension, e, Srb, totalBytes,
                                                   &sgReady, &sgCount, 0u,
                                                   bufVa + pfOffBytes, totalBytes);
                                e->Prof.tsc_read_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
                                NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
                                return TRUE;
                            }
                        }
                    }

                    /* 1b. Partial tail prefetch hit across Ring buffer boundary */
                    for (b = 0u; b < ringCnt; b++) {
                        if ((e->PfBufState[b] == PF_BUF_READY || e->PfBufState[b] == PF_BUF_INFLIGHT) &&
                            lba >= e->PfBufLba[b] &&
                            (lba - e->PfBufLba[b]) < (ULONGLONG)e->PfBufBlocks[b]) {
                            if (e->PfBufState[b] == PF_BUF_INFLIGHT) {
                                NvmeWin98WaitPrefetchTarget(e, b);
                            }
                            if (e->PfBufState[b] == PF_BUF_READY) {
                                ULONG hitOffBlks = (ULONG)(lba - e->PfBufLba[b]);
                                ULONG hitBlks = e->PfBufBlocks[b] - hitOffBlks;
                                ULONG hitBytes = hitBlks << e->Dev.lba_shift;
                                ULONGLONG remLba = lba + (ULONGLONG)hitBlks;
                                ULONG remBlks = blocks - hitBlks;
                                ULONG remBytes = remBlks << e->Dev.lba_shift;
                                ULONG maxPfBlks = NvmeWin98BufMaxBlocks(e);

                                if (remBlks <= maxPfBlks) {
                                    PUCHAR bufVa = e->Win98PrefetchVa + b * bufBytes;
                                    ULONG nxt = ringCnt, k;
                                    NvmeWin98CopyToSrb(HwDeviceExtension, e, Srb, totalBytes,
                                                       &sgReady, &sgCount, 0u,
                                                       bufVa + (hitOffBlks << e->Dev.lba_shift),
                                                       hitBytes);
                                    for (k = 0u; k < ringCnt; k++) {
                                        if ((e->PfBufState[k] == PF_BUF_READY ||
                                             e->PfBufState[k] == PF_BUF_INFLIGHT) &&
                                            e->PfBufLba[k] == remLba &&
                                            e->PfBufBlocks[k] >= remBlks) {
                                            nxt = k;
                                            break;
                                        }
                                    }
                                    if (nxt < ringCnt) {
                                        if (e->PfBufState[nxt] == PF_BUF_INFLIGHT) {
                                            NvmeWin98WaitPrefetchTarget(e, nxt);
                                        }
                                    } else {
                                        ULONGLONG availDisk = e->Dev.total_blocks - remLba;
                                        ULONG wantBlks = ((ULONGLONG)maxPfBlks > availDisk)
                                                         ? (ULONG)availDisk : maxPfBlks;
                                        wantBlks = NvmeWin98ClampToJump(e, remLba, wantBlks, NULL);
                                        nxt = NvmeWin98PickRingBufMask(e, 1u << b);
                                        if (nxt >= ringCnt) {
                                            NvmeWin98WaitPrefetchTarget(e, NVME_WIN98_PF_MAX_RING);
                                            nxt = (b + 1u) % ringCnt;
                                        }
                                        if (wantBlks >= remBlks &&
                                            NvmeWin98StartAsyncPrefetch(e, nxt, remLba, wantBlks) == NVME_OK) {
                                            NvmeWin98WaitPrefetchTarget(e, nxt);
                                        }
                                    }
                                    if (nxt < ringCnt &&
                                        e->PfBufState[nxt] == PF_BUF_READY &&
                                        e->PfBufLba[nxt] == remLba &&
                                        e->PfBufBlocks[nxt] >= remBlks) {
                                        PUCHAR nxtVa = e->Win98PrefetchVa + nxt * bufBytes;
                                        ULONG streak = NvmeWin98TrackSeqRead(e, lba, blocks, totalBytes);
                                        e->Prof.read_pf_partial++;
                                        NvmeWin98ProfTraceRead(e, lba, blocks, 2u);
                                        NvmeWin98MaybeLaunchLookahead(e, nxt, totalBytes, streak);
                                        NvmeWin98CopyToSrb(HwDeviceExtension, e, Srb, totalBytes,
                                                           &sgReady, &sgCount, hitBytes,
                                                           nxtVa, remBytes);
                                        e->Prof.tsc_read_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
                                        NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
                                        return TRUE;
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
            }

            /* 1c. Cache miss: drain any stale background I/O, then launch 4K-aligned sliding ring */
            NvmeWin98WaitPrefetchTarget(e, NVME_WIN98_PF_MAX_RING);
            {
                ULONG streak = NvmeWin98TrackSeqRead(e, lba, blocks, totalBytes);
                ULONG maxPfBlks = NvmeWin98BufMaxBlocks(e);
                if (streak >= 2u && maxPfBlks > 0u) {
                    ULONG alignMask = (e->Dev.lba_shift < 12u) ? ((1u << (12u - e->Dev.lba_shift)) - 1u) : 0u;
                    ULONGLONG baseLba = (totalBytes >= 32768u) ? (lba & ~(ULONGLONG)alignMask) : lba;
                    ULONG leadBlks = (ULONG)(lba - baseLba);
                    ULONG maxPfBytes = maxPfBlks << e->Dev.lba_shift;
                    ULONG wantBytes = (streak == 2u && totalBytes <= 16384u && maxPfBytes > 131072u)
                                      ? 131072u : maxPfBytes;
                    ULONG wantBlks = wantBytes >> e->Dev.lba_shift;
                    ULONGLONG availDisk = e->Dev.total_blocks - baseLba;
                    ULONG k;

                    if ((ULONGLONG)wantBlks > availDisk) wantBlks = (ULONG)availDisk;
                    if (wantBlks > maxPfBlks) wantBlks = maxPfBlks;
                    wantBlks = NvmeWin98ClampToJump(e, baseLba, wantBlks, NULL);
                    if (wantBlks <= leadBlks + blocks && leadBlks > 0u) {
                        baseLba = lba;
                        leadBlks = 0u;
                        availDisk = e->Dev.total_blocks - baseLba;
                        wantBlks = wantBytes >> e->Dev.lba_shift;
                        if ((ULONGLONG)wantBlks > availDisk) wantBlks = (ULONG)availDisk;
                        if (wantBlks > maxPfBlks) wantBlks = maxPfBlks;
                        wantBlks = NvmeWin98ClampToJump(e, baseLba, wantBlks, NULL);
                    }
                    if (wantBlks > leadBlks + blocks) {
                        for (k = 0u; k < NVME_WIN98_PF_MAX_RING; k++) {
                            e->PfBufState[k] = PF_BUF_EMPTY;
                            e->PfBufBlocks[k] = 0u;
                        }
                        if (NvmeWin98StartAsyncPrefetch(e, 0u, baseLba, wantBlks) == NVME_OK) {
                            NvmeWin98WaitPrefetchTarget(e, 0u);
                            if (e->PfBufState[0] == PF_BUF_READY) {
                                e->Prof.read_pf_refills++;
                                NvmeWin98ProfTraceRead(e, lba, blocks, 3u);
                                if (totalBytes >= 32768u || streak >= 8u) {
                                    NvmeWin98MaybeLaunchLookahead(e, 0u, totalBytes, streak);
                                }
                                NvmeWin98CopyToSrb(HwDeviceExtension, e, Srb, totalBytes,
                                                   &sgReady, &sgCount, 0u,
                                                   e->Win98PrefetchVa + (leadBlks << e->Dev.lba_shift),
                                                   totalBytes);
                                e->Prof.tsc_read_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
                                NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
                                return TRUE;
                            }
                        }
                    }
                }
            }
        }

        sgBuiltOk = sgReady ? (sgCount > 0u ? TRUE : FALSE)
                            : NvmeBuildSgList(HwDeviceExtension, Srb, totalBytes, e->SgBuf,
                                              NVME_MAX_PHYS_BREAKS + 4u, &sgCount);
        if (sgBuiltOk) {
            if (e->Dev.max_xfer_bytes == 0u || totalBytes <= e->Dev.max_xfer_bytes) {
                ULONGLONG tIo = NvmeRdtsc();
                int rc = nvme_rw_sg_sync(&e->Dev, isWrite ? 1 : 0, lba, blocks, e->SgBuf, sgCount);
                if (!isWrite) e->Prof.tsc_read_zc_io_k += (uint32_t)((NvmeRdtsc() - tIo) >> 10);
                if (rc == NVME_OK) {
                    if (isWrite) {
                        e->Prof.write_zero_copy++;
                        e->Prof.tsc_write_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
                    } else {
                        e->Prof.read_zero_copy++;
                        NvmeWin98ProfTraceRead(e, lba, blocks, 4u);
                        e->Prof.tsc_read_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
                    }
                    NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
                    return TRUE;
                }
                if (rc != NVME_ERR_UNALIGNED) {
                    NvmeSetSense(e, (rc == NVME_ERR_TIMEOUT) ? SENSE_HARDWARE_ERROR : SENSE_MEDIUM_ERROR,
                                 ASC_NO_ASC, 0u);
                    NvmeCompleteSrb(HwDeviceExtension, Srb,
                                    (rc == NVME_ERR_TIMEOUT) ? SRB_STATUS_TIMEOUT : SRB_STATUS_ERROR);
                    return TRUE;
                }
            } else {
                ULONG maxBlks = e->Dev.max_xfer_bytes >> e->Dev.lba_shift;
                ULONG idx = 0u, off = 0u;
                BOOLEAN fallbackBounce = FALSE;

                if (maxBlks == 0u) maxBlks = 1u;
                while (doneBlks < blocks) {
                    ULONG rem = blocks - doneBlks;
                    ULONG chunk = (rem > maxBlks) ? maxBlks : rem;
                    ULONG needBytes = chunk << e->Dev.lba_shift;
                    ULONG sliceCnt = 0u;
                    ULONG nextIdx = idx, nextOff = off;
                    int rc;

                    while (needBytes > 0u && nextIdx < sgCount) {
                        ULONG avail = e->SgBuf[nextIdx].len - nextOff;
                        ULONG take = (avail > needBytes) ? needBytes : avail;
                        if (sliceCnt >= NVME_MAX_PHYS_BREAKS + 4u) {
                            nextIdx = sgCount;
                            break;
                        }
                        e->SgSlice[sliceCnt].phys_addr = e->SgBuf[nextIdx].phys_addr + (uint64_t)nextOff;
                        e->SgSlice[sliceCnt].len = take;
                        sliceCnt++;
                        needBytes -= take;
                        nextOff += take;
                        if (nextOff >= e->SgBuf[nextIdx].len) {
                            nextIdx++;
                            nextOff = 0u;
                        }
                    }
                    if (needBytes != 0u || sliceCnt == 0u) {
                        fallbackBounce = TRUE;
                        break;
                    }
                    rc = nvme_rw_sg_sync(&e->Dev, isWrite ? 1 : 0,
                                         lba + (ULONGLONG)doneBlks, chunk,
                                         e->SgSlice, sliceCnt);
                    if (rc == NVME_OK) {
                        doneBlks += chunk;
                        idx = nextIdx;
                        off = nextOff;
                        continue;
                    }
                    if (rc == NVME_ERR_UNALIGNED) {
                        fallbackBounce = TRUE;
                        break;
                    }
                    NvmeSetSense(e, (rc == NVME_ERR_TIMEOUT) ? SENSE_HARDWARE_ERROR : SENSE_MEDIUM_ERROR,
                                 ASC_NO_ASC, 0u);
                    NvmeCompleteSrb(HwDeviceExtension, Srb,
                                    (rc == NVME_ERR_TIMEOUT) ? SRB_STATUS_TIMEOUT : SRB_STATUS_ERROR);
                    return TRUE;
                }
                if (!fallbackBounce && doneBlks == blocks) {
                    if (isWrite) {
                        e->Prof.write_zero_copy++;
                        e->Prof.tsc_write_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
                    } else {
                        e->Prof.read_zero_copy++;
                        NvmeWin98ProfTraceRead(e, lba, blocks, 4u);
                        e->Prof.tsc_read_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
                    }
                    NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
                    return TRUE;
                }
            }
        }

        if (isWrite) {
            e->Prof.write_bounce++;
        } else {
            e->Prof.read_bounce++;
            NvmeWin98ProfTraceRead(e, lba, blocks, 5u);
        }

        {
            PUCHAR bounceVa = (PUCHAR)e->Dev.scratch_va;
            nvme_sg_entry_t *bounceSg = e->Win98BounceSg;
            ULONG bouncePages = (e->Win98BouncePages > 0u) ? e->Win98BouncePages : 1u;
            ULONG bounceBytes;
            ULONG maxBlks;

            if (e->Win98PrefetchVa != NULL && e->Win98PrefetchPages > 0u) {
                NvmeInvalidateWin98Prefetch(e);
                bounceVa = e->Win98PrefetchVa;
                bounceSg = e->Win98PrefetchSg;
                bouncePages = e->Win98PrefetchPages;
            }
            bounceBytes = bouncePages * NVME_PAGE_SIZE;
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
                if (sgPages > bouncePages) sgPages = bouncePages;
                if (isWrite) {
                    ScsiPortWriteRegisterBufferUchar(bounceVa,
                                                     (PUCHAR)Srb->DataBuffer + byteOff,
                                                     byteLen);
                }
                bounceSg[sgPages - 1u].len = (lastLen != 0u) ? lastLen : NVME_PAGE_SIZE;
                rc = nvme_rw_sg_sync(&e->Dev, isWrite ? 1 : 0, lba + (ULONGLONG)doneBlks,
                                     chunk, bounceSg, sgPages);
                bounceSg[sgPages - 1u].len = NVME_PAGE_SIZE;
                if (rc != NVME_OK) {
                    NvmeSetSense(e, (rc == NVME_ERR_TIMEOUT) ? SENSE_HARDWARE_ERROR : SENSE_MEDIUM_ERROR,
                                 ASC_NO_ASC, 0u);
                    NvmeCompleteSrb(HwDeviceExtension, Srb,
                                    (rc == NVME_ERR_TIMEOUT) ? SRB_STATUS_TIMEOUT : SRB_STATUS_ERROR);
                    return TRUE;
                }
                if (!isWrite) {
                    ScsiPortReadRegisterBufferUchar(bounceVa,
                                                    (PUCHAR)Srb->DataBuffer + byteOff,
                                                    byteLen);
                }
                doneBlks += chunk;
            }
            if (isWrite) {
                e->Prof.tsc_write_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
            } else {
                e->Prof.tsc_read_total_k += (uint32_t)((NvmeRdtsc() - tscStart) >> 10);
            }
            NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
            return TRUE;
        }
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

        if (isWrite) {
            NvmeRecordTrimWrite(e, lba, blocks, totalBytes);
        }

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
                e->Prof.flush_count++;
                e->DirtyWriteSectors = 0u;
                NvmeInvalidateWin98Prefetch(e);
                (void)nvme_flush_sync(&e->Dev);
#endif
            }
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else if (Srb->Function == SRB_FUNCTION_SHUTDOWN) {
            /* Flush volatile write cache and issue NVMe CC.SHN_NORMAL shutdown notification
             * (critical on NT 4.0 and Win98/Me, which have no HwAdapterControl ScsiStopAdapter).
             * NEVER invoke pageable VMM int 20h registry services here: on Win9x/Me VMM has
             * already flushed and closed SYSTEM.DAT/CLASSES.DAT prior to IOS shutdown! */
#ifdef WIN2K
            ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NULL, 0);
#else
            e->DirtyWriteSectors = 0u;
            e->TrimMailboxActive = FALSE;
            e->TrimMailboxRespLin = 0u;
            e->TrimMailboxLba = 0ULL;
            NvmeWin98ClearTrimSession(e);
            NvmeInvalidateWin98Prefetch(e);
            if (e->FastMapPte != NULL && e->FastMapVa != NULL) {
                ULONG fl = NvmeIrqSave();
                *e->FastMapPte = e->FastMapOrigPte;
                NvmeInvlpg(e->FastMapVa);
                NvmeIrqRestore(fl);
            }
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
        } else if (Srb->Function == SRB_FUNCTION_IO_CONTROL) {
            static const UCHAR kTrimSig[8] = { 'N','V','M','E','2','K','T','R' };
            NVME_SRB_IO_CTL ioCtl;
            BOOLEAN sigOk = TRUE;
            ULONG k;

            Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
            if (Srb->DataBuffer && Srb->DataTransferLength >= sizeof(ioCtl)) {
                ScsiPortMoveMemory(&ioCtl, Srb->DataBuffer, sizeof(ioCtl));
                if (ioCtl.HeaderLength == sizeof(ioCtl) &&
                    Srb->DataTransferLength >= ioCtl.HeaderLength &&
                    ioCtl.Length <= Srb->DataTransferLength - ioCtl.HeaderLength) {
                    for (k = 0u; k < 8u; k++) {
                        if (ioCtl.Signature[k] != kTrimSig[k]) {
                            sigOk = FALSE;
                            break;
                        }
                    }
                    if (sigOk) {
                        PUCHAR payPtr = (PUCHAR)Srb->DataBuffer + ioCtl.HeaderLength;
                        UCHAR out16[16];
                        BOOLEAN handled = FALSE;

                        NvmeEnsureReadyAfterShutdown(e);
#ifdef WIN2K
                        if (e->Dev.ready) {
                            osal_w32(e->Dev.mmio, NVME_REG_INTMS, 0xFFFFFFFFu);
                            (void)osal_r32(e->Dev.mmio, NVME_REG_INTMS);
                        }
#endif
                        if ((ioCtl.ControlCode & 0xFFFFFF00u) == 0x00005500u &&
                            ioCtl.Length >= 16u) {
                            NvmeWin98RunTrimCaptureOp(e, (UCHAR)(ioCtl.ControlCode & 0xFFu), out16);
                            ScsiPortMoveMemory(payPtr, out16, 16u);
                            handled = TRUE;
                        } else if ((ioCtl.ControlCode == 0x00003B55u ||
                                    ioCtl.ControlCode == 0x00003B56u) &&
                                   ioCtl.Length >= 16u) {
                            NvmeWin98RunDsmWriteBufferOp(
                                e, (UCHAR)(ioCtl.ControlCode & 0xFFu), payPtr, ioCtl.Length);
                            NvmeWin98RunTrimCaptureOp(e, 0x04u, out16);
                            ScsiPortMoveMemory(payPtr, out16, 16u);
                            handled = TRUE;
                        }
#ifdef WIN2K
                        if (e->Dev.ready) {
                            osal_w32(e->Dev.mmio, NVME_REG_INTMC, 1u);
                        }
#endif
                        ioCtl.ReturnCode = handled ? 0u : (ULONG)SRB_STATUS_INVALID_REQUEST;
                        ScsiPortMoveMemory(Srb->DataBuffer, &ioCtl, sizeof(ioCtl));
                        if (handled) {
                            Srb->SrbStatus = SRB_STATUS_SUCCESS;
                        }
                    }
                }
            }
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
#ifndef WIN2K
        if (Srb->Cdb[2] == 0xDFu && Srb->Cdb[3] == 0x52u &&
            Srb->DataBuffer && Srb->DataTransferLength >= sizeof(nvme98_prof_t)) {
            NvmeWin98RunRawReadProbe(e);
            NvmeWin98PopulateProfMeta(e);
            ScsiPortMoveMemory(Srb->DataBuffer, &e->Prof, sizeof(nvme98_prof_t));
            Srb->DataTransferLength = sizeof(nvme98_prof_t);
            if (Srb->Cdb[5] == 0x01u) {
                NvmeWin98ResetProf(e);
            }
            NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
            return TRUE;
        }
        if (Srb->Cdb[2] == 0xDFu && (Srb->Cdb[3] == 0x53u || Srb->Cdb[3] == 0x54u) &&
            Srb->DataBuffer && Srb->DataTransferLength >= 16u) {
            UCHAR opRes[16];
            NvmeWin98RunCanaryScratchOp(e, (Srb->Cdb[3] == 0x53u) ? TRUE : FALSE, opRes);
            ScsiPortMoveMemory(Srb->DataBuffer, opRes, 16u);
            Srb->DataTransferLength = 16u;
            NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
            return TRUE;
        }
        if (Srb->Cdb[2] == 0xDFu && Srb->Cdb[3] == 0x55u &&
            Srb->DataBuffer && Srb->DataTransferLength >= 16u) {
            UCHAR opRes[16];
            NvmeWin98RunTrimCaptureOp(e, Srb->Cdb[5], opRes);
            ScsiPortMoveMemory(Srb->DataBuffer, opRes, 16u);
            Srb->DataTransferLength = 16u;
            NvmeCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
            return TRUE;
        }
#endif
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

#ifndef WIN2K
    case SCSIOP_WRITE_BUFFER: {
        if (Srb->Cdb[2] == 0xDFu && (Srb->Cdb[3] == 0x55u || Srb->Cdb[3] == 0x56u)) {
            if (!e->Dev.ready) {
                NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
                status = SRB_STATUS_ERROR;
                break;
            }
            NvmeWin98RunDsmWriteBufferOp(e, Srb->Cdb[3], Srb->DataBuffer, Srb->DataTransferLength);
            NvmeSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
            break;
        }
        NvmeSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        status = SRB_STATUS_INVALID_REQUEST;
        break;
    }
#endif

    case SCSIOP_SYNCHRONIZE_CACHE: {
        NvmeEnsureReadyAfterShutdown(e);
        if (!e->Dev.ready) {
            NvmeSetSense(e, SENSE_NOT_READY, ASC_LUN_NOT_READY, 0u);
            status = SRB_STATUS_ERROR;
            break;
        }
#ifndef WIN2K
        e->Prof.flush_count++;
        e->DirtyWriteSectors = 0u;
        NvmeInvalidateWin98Prefetch(e);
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
