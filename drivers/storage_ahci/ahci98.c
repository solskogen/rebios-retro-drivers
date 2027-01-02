/*
 * ahci98.c - Windows 98 / 98SE / Win2k / XP / XP x64 SCSI Miniport Driver for SATA AHCI
 * Hardware: PCI\VEN_8086&DEV_31E3 (Intel Gemini Lake SATA AHCI) & Generic PCI\CC_010601
 *
 * Deployed as \WINDOWS\SYSTEM\IOSUBSYS\ahci98.mpd (Win98) or
 * \WINNT\SYSTEM32\DRIVERS\ahci2k.sys (Win2k / XP / XP x64, Start=0 boot-capable).
 * Imports ONLY scsiport.sys.
 */
#if !defined(_AMD64_) && !defined(_X86_)
#define _X86_ 1
#endif

#include <ntdef.h>
#include <miniport.h>
#include <srb.h>
#include <scsi.h>

#include "ahci_core.h"

#define AHCI_MAX_TRANSFER_LEN       65536u
#define AHCI_MAX_PHYS_BREAKS        32u
#define AHCI_WD_PERIOD_US           20000u
#define AHCI_WD_MAX_TICKS           250u

#define SENSE_NO_SENSE              0x00u
#define SENSE_NOT_READY             0x02u
#define SENSE_MEDIUM_ERROR          0x03u
#define SENSE_ILLEGAL_REQUEST       0x05u

#define ASC_NO_ASC                  0x00u
#define ASC_LBA_OUT_OF_RANGE        0x21u
#define ASC_INVALID_COMMAND         0x20u
#define ASC_INVALID_CDB_FIELD       0x24u
#define ASC_LUN_NOT_READY           0x04u

typedef struct _AHCI_DEV_EXT {
    PUCHAR              MmioBase;
    ahci_hba_t          Hba;
    BOOLEAN             WasShutdown;

    PSCSI_REQUEST_BLOCK ActiveSrb;
    ULONG               WdTicks;

    UCHAR               LastSenseKey;
    UCHAR               LastAsc;
    UCHAR               LastAscq;

    ahci_sg_entry_t     SgBuf[AHCI_MAX_PHYS_BREAKS + 4u];
#ifndef WIN2K
    UCHAR               MapPhysThunk[32];
#else
    ULONG               BusNumber;
    ULONG               SlotNumber;
#endif
} AHCI_DEV_EXT, *PAHCI_DEV_EXT;

static VOID AhciSetSense(PAHCI_DEV_EXT e, UCHAR key, UCHAR asc, UCHAR ascq) {
    e->LastSenseKey = key;
    e->LastAsc = asc;
    e->LastAscq = ascq;
}

static ULONG AhciFillSense(PAHCI_DEV_EXT e, PVOID buf, ULONG bufLen) {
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

static VOID AhciCompleteSrb(PVOID HwDeviceExtension, PSCSI_REQUEST_BLOCK Srb, UCHAR SrbStatus) {
    PAHCI_DEV_EXT e = (PAHCI_DEV_EXT)HwDeviceExtension;
    if (SrbStatus == SRB_STATUS_SUCCESS) {
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Srb->ScsiStatus = SCSISTAT_GOOD;
    } else {
        Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
        if (Srb->SenseInfoBuffer && Srb->SenseInfoBufferLength >= 14u &&
            !(Srb->SrbFlags & SRB_FLAGS_DISABLE_AUTOSENSE)) {
            AhciFillSense(e, Srb->SenseInfoBuffer, Srb->SenseInfoBufferLength);
            SrbStatus = (UCHAR)(SrbStatus | SRB_STATUS_AUTOSENSE_VALID);
        }
        Srb->SrbStatus = SrbStatus;
    }
    ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
    ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
}

#ifndef WIN2K
static PVOID AhciMapPhysLinear(PAHCI_DEV_EXT e, ULONG physAddr, ULONG byteLen) {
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

static BOOLEAN AhciBuildSgList(
    PVOID HwDeviceExtension,
    PSCSI_REQUEST_BLOCK Srb,
    ULONG totalBytes,
    ahci_sg_entry_t *sg,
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
#ifdef WIN2K
        phys64 = ((uint64_t)(ULONG)pa.HighPart << 32) | (uint64_t)(ULONG)pa.LowPart;
#else
        phys64 = (uint64_t)ScsiPortConvertPhysicalAddressToUlong(pa);
#endif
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

static VOID AhciFinishActive(PVOID HwDeviceExtension, PAHCI_DEV_EXT e, int st) {
    PSCSI_REQUEST_BLOCK srb = e->ActiveSrb;
    e->ActiveSrb = NULL;
    e->WdTicks = 0u;
    if (!srb) return;

    if (st == AHCI_OK) {
        AhciCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_SUCCESS);
    } else {
        AhciSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
        AhciCompleteSrb(HwDeviceExtension, srb, SRB_STATUS_ERROR);
    }
}

static BOOLEAN NTAPI HwInterrupt(PVOID HwDeviceExtension) {
    PAHCI_DEV_EXT e = (PAHCI_DEV_EXT)HwDeviceExtension;
    int completed = 0, st = AHCI_OK;
    uint8_t port = 0u;
    int serviced = ahci_handle_irq(&e->Hba, &completed, &port, &st);
    if (completed && e->ActiveSrb) {
        AhciFinishActive(HwDeviceExtension, e, st);
    }
    return serviced ? TRUE : FALSE;
}

static VOID NTAPI AhciWatchdog(PVOID HwDeviceExtension) {
    PAHCI_DEV_EXT e = (PAHCI_DEV_EXT)HwDeviceExtension;
    int completed = 0, st = AHCI_OK;
    if (!e->ActiveSrb) return;

    (void)ahci_handle_irq(&e->Hba, &completed, NULL, &st);
    if (completed) {
        AhciFinishActive(HwDeviceExtension, e, st);
        return;
    }

    e->WdTicks++;
    if (e->WdTicks >= AHCI_WD_MAX_TICKS) {
        (void)ahci_init(&e->Hba, 1);
        AhciFinishActive(HwDeviceExtension, e, AHCI_ERR_TIMEOUT);
        return;
    }
    ScsiPortNotification(RequestTimerCall, HwDeviceExtension, AhciWatchdog, AHCI_WD_PERIOD_US);
}

#ifdef WINNT4
typedef struct _AHCI_NT4_SCAN {
    ULONG LastBus;
    ULONG NextDevFn;
} AHCI_NT4_SCAN;
#endif

static ULONG NTAPI HwFindAdapter(
    PVOID HwDeviceExtension,
    PVOID Context,
    PVOID BusInformation,
    PCHAR ArgumentString,
    PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    PBOOLEAN Again)
{
    PAHCI_DEV_EXT e = (PAHCI_DEV_EXT)HwDeviceExtension;
    PACCESS_RANGE abarRange = NULL;
    PVOID uncached;
    UCHAR pciCfg[64];
    ULONG bar5Phys = 0u;
    ULONG i;

    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;
    if (ConfigInfo->NumberOfAccessRanges == 0) {
        return SP_RETURN_NOT_FOUND;
    }

#ifdef WINNT4
    {
        AHCI_NT4_SCAN *scan = (AHCI_NT4_SCAN *)Context;
        ULONG bus = ConfigInfo->SystemIoBusNumber;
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

            for (i = 0u; i < sizeof(pciCfg); i++) pciCfg[i] = 0u;
            if (ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration,
                                   bus, slot, pciCfg, sizeof(pciCfg)) != sizeof(pciCfg)) {
                if (fn == 0u) devFn |= 7u;
                continue;
            }
            vid = (USHORT)pciCfg[0] | ((USHORT)pciCfg[1] << 8);
            if (vid == 0xFFFFu || vid == 0x0000u) {
                if (fn == 0u) devFn |= 7u;
                continue;
            }
            if (pciCfg[11] == 0x01u && pciCfg[10] == 0x06u && pciCfg[9] == 0x01u) {
                ULONG rawBar5 = (ULONG)pciCfg[0x24] | ((ULONG)pciCfg[0x25] << 8) |
                                ((ULONG)pciCfg[0x26] << 16) | ((ULONG)pciCfg[0x27] << 24);
                ULONG phys5 = rawBar5 & ~0x0Fu;
                if ((rawBar5 & 0x01u) == 0u && phys5 != 0u) {
                    UCHAR irqLine = pciCfg[0x3C];
                    PACCESS_RANGE r0 = &((*ConfigInfo->AccessRanges)[0]);
                    ConfigInfo->SlotNumber = slot;
                    r0->RangeStart.LowPart = phys5;
                    r0->RangeStart.HighPart = 0;
                    r0->RangeLength = 0x2000u;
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
            if (fn == 0u && (pciCfg[0x0E] & 0x80u) == 0u) {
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

    for (i = 0u; i < sizeof(pciCfg); i++) pciCfg[i] = 0u;
    if (ScsiPortGetBusData(HwDeviceExtension, PCIConfiguration,
                           ConfigInfo->SystemIoBusNumber, ConfigInfo->SlotNumber,
                           pciCfg, sizeof(pciCfg)) == sizeof(pciCfg)) {
        USHORT vid = (USHORT)pciCfg[0] | ((USHORT)pciCfg[1] << 8);
        UCHAR progif = pciCfg[9];
        UCHAR subcls = pciCfg[10];
        UCHAR cls    = pciCfg[11];
        USHORT pciCmd = (USHORT)pciCfg[4] | ((USHORT)pciCfg[5] << 8);
        USHORT want   = (USHORT)((pciCmd | 0x0006u) & (USHORT)~0x0400u);

        if (vid == 0xFFFFu || cls != 0x01u || subcls != 0x06u || progif != 0x01u) {
            return SP_RETURN_NOT_FOUND;
        }
        bar5Phys = ((ULONG)pciCfg[0x24] | ((ULONG)pciCfg[0x25] << 8) |
                    ((ULONG)pciCfg[0x26] << 16) | ((ULONG)pciCfg[0x27] << 24)) & ~0x0Fu;
        if (want != pciCmd) {
            ScsiPortSetBusDataByOffset(HwDeviceExtension, PCIConfiguration,
                                       ConfigInfo->SystemIoBusNumber, ConfigInfo->SlotNumber,
                                       &want, 4u, sizeof(want));
        }
    }

    /* Select AHCI ABAR (BAR5) from AccessRanges */
    for (i = 0u; i < ConfigInfo->NumberOfAccessRanges; i++) {
        PACCESS_RANGE r = &((*ConfigInfo->AccessRanges)[i]);
        if (r->RangeInMemory && bar5Phys != 0u &&
            r->RangeStart.HighPart == 0 && r->RangeStart.LowPart == bar5Phys) {
            abarRange = r;
            break;
        }
    }
#ifdef WIN2K
    if (!abarRange) {
        for (i = ConfigInfo->NumberOfAccessRanges; i > 0u; i--) {
            PACCESS_RANGE r = &((*ConfigInfo->AccessRanges)[i - 1u]);
            if (r->RangeInMemory && r->RangeLength >= 0x400u) {
                abarRange = r;
                break;
            }
        }
    }
    if (!abarRange || !abarRange->RangeInMemory) {
        return SP_RETURN_NOT_FOUND;
    }

#ifndef _WIN64
    if (abarRange->RangeStart.HighPart != 0) {
        return SP_RETURN_ERROR;
    }
#endif

    e->MmioBase = (PUCHAR)ScsiPortGetDeviceBase(
        HwDeviceExtension,
        ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber,
        abarRange->RangeStart,
        abarRange->RangeLength,
        FALSE);
    if (!e->MmioBase) {
        return SP_RETURN_ERROR;
    }
    e->BusNumber = ConfigInfo->SystemIoBusNumber;
    e->SlotNumber = ConfigInfo->SlotNumber;
#else
    if (abarRange && abarRange->RangeInMemory && abarRange->RangeStart.HighPart == 0) {
        e->MmioBase = (PUCHAR)ScsiPortGetDeviceBase(
            HwDeviceExtension,
            ConfigInfo->AdapterInterfaceType,
            ConfigInfo->SystemIoBusNumber,
            abarRange->RangeStart,
            abarRange->RangeLength,
            FALSE);
        if (!e->MmioBase) {
            return SP_RETURN_ERROR;
        }
        if ((ULONG_PTR)e->MmioBase == (ULONG_PTR)abarRange->RangeStart.LowPart &&
            abarRange->RangeStart.LowPart >= 0x00100000u) {
            ULONG mapLen = (abarRange->RangeLength < 0x1000u) ? 0x1000u : abarRange->RangeLength;
            PUCHAR mapped = (PUCHAR)AhciMapPhysLinear(e, abarRange->RangeStart.LowPart, mapLen);
            if (!mapped) return SP_RETURN_ERROR;
            e->MmioBase = mapped;
        }
    } else if (bar5Phys >= 0x00100000u) {
        /* Win98 SCSIPORT.PDR may truncate AccessRanges before BAR5; map ABAR directly */
        PUCHAR mapped = (PUCHAR)AhciMapPhysLinear(e, bar5Phys, 0x1000u);
        if (!mapped) return SP_RETURN_ERROR;
        e->MmioBase = mapped;
    } else {
        return SP_RETURN_NOT_FOUND;
    }
#endif

    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = AHCI_MAX_PORTS;
    if (ConfigInfo->Length >=
        FIELD_OFFSET(PORT_CONFIGURATION_INFORMATION, MaximumNumberOfLogicalUnits) + sizeof(UCHAR)) {
        ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    }
    ConfigInfo->MaximumTransferLength = AHCI_MAX_TRANSFER_LEN;
    ConfigInfo->NumberOfPhysicalBreaks = AHCI_MAX_PHYS_BREAKS;
    ConfigInfo->Master = TRUE;
    ConfigInfo->Dma32BitAddresses = TRUE;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->NeedPhysicalAddresses = TRUE;
    ConfigInfo->MapBuffers = TRUE;
#ifdef WIN2K
    ConfigInfo->CachesData = TRUE;
#else
    ConfigInfo->CachesData = FALSE;
#endif
    ConfigInfo->AlignmentMask = 0x1u;

    ahci_setup(&e->Hba, e->MmioBase);
    e->WasShutdown = FALSE;
    e->ActiveSrb = NULL;
    AhciSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);

    {
        /*
         * Allocate one 4 KiB DMA page per actually-implemented SATA port (reading
         * AHCI_REG_PI from ABAR) rather than all 6 max ports. On Intel Gemini Lake
         * (2 ports implemented), this cuts Win98 uncached DMA from 28 KiB to 12 KiB
         * and resolves each page's physical address independently (<= 4096 B/page).
         */
        ULONG     piMask = osal_r32(e->MmioBase, AHCI_REG_PI);
        ULONG     numImpl = 0u, allocBytes, exactBytes;
        ULONG     p, slotIdx = 0u;
        PVOID     portVa[AHCI_MAX_PORTS];
        uint64_t  portPa[AHCI_MAX_PORTS];

        if (piMask == 0xFFFFFFFFu) {
            return SP_RETURN_ERROR;
        }
        for (p = 0u; p < AHCI_MAX_PORTS; p++) {
            portVa[p] = NULL;
            portPa[p] = 0u;
            if (piMask & (1u << p)) {
                numImpl++;
            }
        }
        if (numImpl == 0u) {
            numImpl = 1u;
        }

        exactBytes = numImpl * AHCI_PORT_DMA_BYTES;
        allocBytes = exactBytes + AHCI_PORT_DMA_BYTES;
        uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, allocBytes);
        if (!uncached) {
            uncached = ScsiPortGetUncachedExtension(HwDeviceExtension, ConfigInfo, exactBytes);
            if (!uncached || (((ULONG_PTR)uncached) & 4095u) != 0u) {
                return SP_RETURN_ERROR;
            }
        }

        {
            ULONG_PTR rawAddr = (ULONG_PTR)uncached;
            ULONG_PTR alignedAddr = (rawAddr + 4095u) & ~(ULONG_PTR)4095u;
            for (p = 0u; p < AHCI_MAX_PORTS; p++) {
                ULONG physLen = 0u;
                SCSI_PHYSICAL_ADDRESS pa;
                uint64_t phys64;
                PVOID va;

                if ((piMask & (1u << p)) == 0u) {
                    continue;
                }
                va = (PVOID)(alignedAddr + (ULONG_PTR)slotIdx * AHCI_PORT_DMA_BYTES);
                slotIdx++;
                pa = ScsiPortGetPhysicalAddress(HwDeviceExtension, NULL, va, &physLen);
#ifdef WIN2K
                phys64 = ((uint64_t)(ULONG)pa.HighPart << 32) | (uint64_t)(ULONG)pa.LowPart;
#else
                phys64 = (uint64_t)ScsiPortConvertPhysicalAddressToUlong(pa);
#endif
                if (phys64 == 0u || physLen < AHCI_PORT_DMA_BYTES) {
                    return SP_RETURN_ERROR;
                }
                portVa[p] = va;
                portPa[p] = phys64;
            }
            ahci_attach_dma_pages(&e->Hba, portVa, portPa);
        }
    }

    return SP_RETURN_FOUND;
}

static VOID AhciEnsureReadyAfterShutdown(PAHCI_DEV_EXT e) {
    if (e->WasShutdown) {
        e->WasShutdown = FALSE;
        (void)ahci_init(&e->Hba, 1);
    }
}

static BOOLEAN NTAPI HwInitialize(PVOID HwDeviceExtension) {
    PAHCI_DEV_EXT e = (PAHCI_DEV_EXT)HwDeviceExtension;
    e->WasShutdown = FALSE;
    e->ActiveSrb = NULL;
    return (ahci_init(&e->Hba, 1) == AHCI_OK) ? TRUE : FALSE;
}

static BOOLEAN NTAPI HwResetBus(PVOID HwDeviceExtension, ULONG PathId) {
    PAHCI_DEV_EXT e = (PAHCI_DEV_EXT)HwDeviceExtension;
    e->WasShutdown = FALSE;
    e->ActiveSrb = NULL;
    (void)ahci_init(&e->Hba, 1);
    ScsiPortCompleteRequest(HwDeviceExtension, (UCHAR)PathId, SP_UNTAGGED, SP_UNTAGGED, SRB_STATUS_BUS_RESET);
    ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
    return TRUE;
}

static BOOLEAN AhciHandleReadWrite(
    PVOID HwDeviceExtension,
    PAHCI_DEV_EXT e,
    ahci_port_t *pt,
    PSCSI_REQUEST_BLOCK Srb,
    BOOLEAN isWrite,
    ULONGLONG lba,
    USHORT blocks)
{
    ULONG totalBytes = (ULONG)blocks * AHCI_SECTOR_SIZE;
    ULONG sgCount = 0u;

    if (blocks == 0u) {
        AhciCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_SUCCESS);
        return TRUE;
    }
    if (lba >= pt->sector_count || (ULONGLONG)blocks > pt->sector_count - lba) {
        AhciSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0u);
        AhciCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
        return TRUE;
    }
    if (Srb->DataTransferLength < totalBytes) {
        AhciSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        AhciCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_DATA_OVERRUN);
        return TRUE;
    }
    if (AhciBuildSgList(HwDeviceExtension, Srb, totalBytes, e->SgBuf,
                        AHCI_MAX_PHYS_BREAKS + 4u, &sgCount)) {
        e->ActiveSrb = Srb;
        e->WdTicks = 0u;
        if (ahci_start_io_sg(&e->Hba, pt->port_num, isWrite ? 1 : 0, lba,
                             blocks, e->SgBuf, sgCount) == AHCI_OK) {
            if (e->ActiveSrb == Srb) {
                ScsiPortNotification(RequestTimerCall, HwDeviceExtension, AhciWatchdog, AHCI_WD_PERIOD_US);
            }
            return TRUE;
        }
        e->ActiveSrb = NULL;
    }
    AhciSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
    AhciCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
    return TRUE;
}

static BOOLEAN NTAPI HwStartIo(PVOID HwDeviceExtension, PSCSI_REQUEST_BLOCK Srb) {
    PAHCI_DEV_EXT e = (PAHCI_DEV_EXT)HwDeviceExtension;
    UCHAR status = SRB_STATUS_SUCCESS;
    ahci_port_t *pt;

    if (Srb->Function == SRB_FUNCTION_RESET_BUS) {
        PSCSI_REQUEST_BLOCK aborted = e->ActiveSrb;
        e->WasShutdown = FALSE;
        e->ActiveSrb = NULL;
        (void)ahci_init(&e->Hba, 1);
        if (aborted && aborted != Srb) {
            aborted->SrbStatus = SRB_STATUS_BUS_RESET;
            ScsiPortNotification(RequestComplete, HwDeviceExtension, aborted);
        }
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
        return TRUE;
    }

    if (e->ActiveSrb != NULL) {
        Srb->SrbStatus = SRB_STATUS_BUSY;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        return TRUE;
    }

    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI) {
        if (Srb->Function == SRB_FUNCTION_FLUSH) {
            uint8_t p;
            AhciEnsureReadyAfterShutdown(e);
            if (e->Hba.mmio) {
                osal_w32(e->Hba.mmio, AHCI_REG_GHC, AHCI_GHC_AE);
                (void)osal_r32(e->Hba.mmio, AHCI_REG_GHC);
            }
            for (p = 0u; p < AHCI_MAX_PORTS; p++) {
                if (e->Hba.ports[p].present) {
                    (void)ahci_flush_sync(&e->Hba, p);
                }
            }
            if (e->Hba.mmio) {
                osal_w32(e->Hba.mmio, AHCI_REG_GHC, AHCI_GHC_AE | AHCI_GHC_IE);
            }
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else if (Srb->Function == SRB_FUNCTION_SHUTDOWN) {
            uint8_t p;
            ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NULL, 0);
            if (!e->WasShutdown) {
                if (e->Hba.mmio) {
                    osal_w32(e->Hba.mmio, AHCI_REG_GHC, AHCI_GHC_AE);
                    (void)osal_r32(e->Hba.mmio, AHCI_REG_GHC);
                }
                for (p = 0u; p < AHCI_MAX_PORTS; p++) {
                    if (e->Hba.ports[p].present) {
                        (void)ahci_flush_sync(&e->Hba, p);
                    }
                }
                ahci_shutdown(&e->Hba);
                e->WasShutdown = TRUE;
            }
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        } else if (Srb->Function == SRB_FUNCTION_RESET_DEVICE ||
                   Srb->Function == SRB_FUNCTION_RESET_LOGICAL_UNIT) {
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

    AhciEnsureReadyAfterShutdown(e);

    if (Srb->PathId != 0 || Srb->Lun != 0 || Srb->TargetId >= AHCI_MAX_PORTS ||
        !e->Hba.ports[Srb->TargetId].present) {
        Srb->SrbStatus = SRB_STATUS_SELECTION_TIMEOUT;
        ScsiPortNotification(RequestComplete, HwDeviceExtension, Srb);
        ScsiPortNotification(NextRequest, HwDeviceExtension, NULL);
        return TRUE;
    }

    pt = &e->Hba.ports[Srb->TargetId];

    switch (Srb->Cdb[0]) {
    case SCSIOP_INQUIRY: {
        UCHAR inq[36];
        ULONG i, n;
        if ((Srb->Cdb[1] & 0x03u) != 0u) {
            AhciSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_CDB_FIELD, 0u);
            AhciCompleteSrb(HwDeviceExtension, Srb, SRB_STATUS_ERROR);
            return TRUE;
        }
        for (i = 0u; i < 36u; i++) inq[i] = ' ';
        inq[0] = 0x00u; inq[1] = 0x00u; inq[2] = 0x02u; inq[3] = 0x02u;
        inq[4] = 31u;   inq[5] = 0x00u; inq[6] = 0x00u; inq[7] = 0x00u;
        inq[8] = 'A'; inq[9] = 'T'; inq[10] = 'A';
        for (i = 0u; i < 16u && pt->model[i] != '\0'; i++) {
            inq[16u + i] = (UCHAR)pt->model[i];
        }
        for (i = 0u; i < 4u && pt->firmware[i] != '\0'; i++) {
            inq[32u + i] = (UCHAR)pt->firmware[i];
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
            Srb->DataTransferLength = AhciFillSense(e, Srb->DataBuffer, Srb->DataTransferLength);
        }
        AhciSetSense(e, SENSE_NO_SENSE, ASC_NO_ASC, 0u);
        break;

    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_VERIFY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_MEDIUM_REMOVAL:
        break;

    case SCSIOP_READ_CAPACITY: {
        UCHAR cap[8];
        ULONG lastLba = (pt->sector_count > 0xFFFFFFFFULL)
                        ? 0xFFFFFFFFu
                        : (pt->sector_count > 0ULL ? (ULONG)(pt->sector_count - 1ULL) : 0u);
        cap[0] = (UCHAR)(lastLba >> 24);
        cap[1] = (UCHAR)(lastLba >> 16);
        cap[2] = (UCHAR)(lastLba >> 8);
        cap[3] = (UCHAR)(lastLba);
        cap[4] = 0x00u; cap[5] = 0x00u; cap[6] = 0x02u; cap[7] = 0x00u;
        if (Srb->DataBuffer && Srb->DataTransferLength >= 8u) {
            ScsiPortMoveMemory(Srb->DataBuffer, cap, 8u);
            Srb->DataTransferLength = 8u;
        }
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

    case SCSIOP_SYNCHRONIZE_CACHE:
        e->ActiveSrb = Srb;
        e->WdTicks = 0u;
        if (ahci_start_flush(&e->Hba, pt->port_num) == AHCI_OK) {
            if (e->ActiveSrb == Srb) {
                ScsiPortNotification(RequestTimerCall, HwDeviceExtension, AhciWatchdog, AHCI_WD_PERIOD_US);
            }
            return TRUE;
        }
        e->ActiveSrb = NULL;
        AhciSetSense(e, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0u);
        status = SRB_STATUS_ERROR;
        break;

    case SCSIOP_READ6:
    case SCSIOP_WRITE6: {
        ULONGLONG lba = (((ULONG)Srb->Cdb[1] & 0x1Fu) << 16) |
                        ((ULONG)Srb->Cdb[2] << 8) | ((ULONG)Srb->Cdb[3]);
        USHORT blocks = Srb->Cdb[4] ? (USHORT)Srb->Cdb[4] : 256u;
        return AhciHandleReadWrite(HwDeviceExtension, e, pt, Srb,
                                   (Srb->Cdb[0] == SCSIOP_WRITE6) ? TRUE : FALSE, lba, blocks);
    }

    case SCSIOP_READ:
    case SCSIOP_WRITE: {
        ULONGLONG lba = ((ULONGLONG)Srb->Cdb[2] << 24) | ((ULONGLONG)Srb->Cdb[3] << 16) |
                        ((ULONGLONG)Srb->Cdb[4] << 8)  | ((ULONGLONG)Srb->Cdb[5]);
        USHORT blocks = (USHORT)(((USHORT)Srb->Cdb[7] << 8) | Srb->Cdb[8]);
        return AhciHandleReadWrite(HwDeviceExtension, e, pt, Srb,
                                   (Srb->Cdb[0] == SCSIOP_WRITE) ? TRUE : FALSE, lba, blocks);
    }

    default:
        status = SRB_STATUS_INVALID_REQUEST;
        AhciSetSense(e, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND, 0u);
        break;
    }

    AhciCompleteSrb(HwDeviceExtension, Srb, status);
    return TRUE;
}

#if defined(WIN2K) && !defined(WINNT4)
static SCSI_ADAPTER_CONTROL_STATUS NTAPI AhciAdapterControl(
    PVOID HwDeviceExtension,
    SCSI_ADAPTER_CONTROL_TYPE ControlType,
    PVOID Parameters)
{
    PAHCI_DEV_EXT e = (PAHCI_DEV_EXT)HwDeviceExtension;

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
    case ScsiStopAdapter: {
        uint8_t p;
        ScsiPortNotification(RequestTimerCall, HwDeviceExtension, NULL, 0);
        for (p = 0u; p < AHCI_MAX_PORTS; p++) {
            if (e->Hba.ports[p].present) {
                (void)ahci_flush_sync(&e->Hba, p);
            }
        }
        ahci_shutdown(&e->Hba);
        e->WasShutdown = TRUE;
        e->ActiveSrb = NULL;
        return ScsiAdapterControlSuccess;
    }
    case ScsiRestartAdapter: {
        USHORT pciHdr[4] = { 0, 0, 0, 0 };
        e->WasShutdown = FALSE;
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
        (void)ahci_init(&e->Hba, 1);
        return ScsiAdapterControlSuccess;
    }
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
    static AHCI_NT4_SCAN s_nt4Scan;
#endif

    for (i = 0u; i < sizeof(hwInit); i++) p[i] = 0;

#if defined(WIN2K) && !defined(WINNT4)
    hwInit.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    hwInit.HwAdapterControl = AhciAdapterControl;
#else
    hwInit.HwInitializationDataSize = FIELD_OFFSET(HW_INITIALIZATION_DATA, HwAdapterControl);
#endif
    hwInit.AdapterInterfaceType = PCIBus;
    hwInit.HwInitialize = HwInitialize;
    hwInit.HwStartIo = HwStartIo;
    hwInit.HwInterrupt = HwInterrupt;
    hwInit.HwFindAdapter = HwFindAdapter;
    hwInit.HwResetBus = HwResetBus;
    hwInit.DeviceExtensionSize = sizeof(AHCI_DEV_EXT);
#if defined(WIN2K) && !defined(WINNT4)
    hwInit.NumberOfAccessRanges = 6;
#else
    hwInit.NumberOfAccessRanges = 1;
#endif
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
