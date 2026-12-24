/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * hdant4.c - Windows NT 4.0 (x86) Native Intel HD Audio Kernel Driver
 *
 * Supported hardware:
 *   - Radxa X2L:       Intel Gemini Lake HDA (8086:3198) + Realtek ALC269VC + GLK HDMI/DP
 *   - LattePanda Iota: Intel Alder Lake-N HDA (8086:54C8) + Realtek ALC269VC + ADL-N HDMI/DP
 *   - Generic Azalia:  Any PCI class 04:03 HDA controller (incl. QEMU ich9-intel-hda)
 *
 * Architecture:
 *   - Pure legacy NT 4.0 kernel driver (imports ONLY NT 4.0 SP0+ ntoskrnl.exe & hal.dll)
 *   - Reuses portable common/hwcore/hda_core.c + common/hwcore/osal_win98.c
 *   - Exposes \Device\HdaNt4 (\DosDevices\HdaNt4) consumed by user-mode WinMM hdant4.dll
 *   - Hybrid PCI INTx ISR + 10 ms backup KTIMER DPC for glitch-free DMA ring tracking
 *   - Lazy ReBIOS-safe GPU 00:02.0 HDMI/DP display audio power-well & pipe setup
 */

#if !defined(_X86_)
#define _X86_ 1
#endif

#include "../../common/win98_wdm.h"

#define OSAL_NO_STRING_PROTOS 1
#include "hda_core.h"
#include "hdant4_ioctl.h"

/* NT 4.0 HAL PCI / Bus / Interrupt imports (ntddk.h / hal.dll) */
__declspec(dllimport) ULONG NTAPI HalGetBusDataByOffset(
    ULONG BusDataType,
    ULONG BusNumber,
    ULONG SlotNumber,
    PVOID Buffer,
    ULONG Offset,
    ULONG Length);

__declspec(dllimport) ULONG NTAPI HalSetBusDataByOffset(
    ULONG BusDataType,
    ULONG BusNumber,
    ULONG SlotNumber,
    PVOID Buffer,
    ULONG Offset,
    ULONG Length);

__declspec(dllimport) BOOLEAN NTAPI HalTranslateBusAddress(
    INTERFACE_TYPE InterfaceType,
    ULONG BusNumber,
    PHYSICAL_ADDRESS BusAddress,
    PULONG AddressSpace,
    PPHYSICAL_ADDRESS TranslatedAddress);

__declspec(dllimport) ULONG NTAPI HalGetInterruptVector(
    INTERFACE_TYPE InterfaceType,
    ULONG BusNumber,
    ULONG BusInterruptLevel,
    ULONG BusInterruptVector,
    PKIRQL Irql,
    PKAFFINITY Affinity);

#define HDA_MMIO_MAP_SIZE           0x4000u
#define HDA_TIMER_PERIOD_100NS      (-100000LL) /* 10 ms relative */

/* Intel Display Engine (GLK / Gen12) Audio MMIO offsets (0x45000..0x66FFF) */
#define IGFX_MMIO_WIN_BASE          0x45000u
#define IGFX_MMIO_WIN_SIZE          0x22000u
#define IGFX_REG(off)               ((ULONG)(off) - IGFX_MMIO_WIN_BASE)

#define IGFX_HSW_PWR_WELL_CTL2      0x45404u
#define IGFX_PW_CTL_REQ_PW2         (2u << 2)
#define IGFX_PW_CTL_STATE_PW2       (1u << 2)
#define IGFX_GLK_PW_CTL_REQ_PW2     (1u << 31)
#define IGFX_GLK_PW_CTL_STATE_PW2   (1u << 30)
#define IGFX_DC_STATE_EN            0x45504u
#define IGFX_DC_STATE_EN_MASK       0x03u
#define IGFX_AUD_PIN_BUF_CTL        0x48414u
#define IGFX_AUD_PIN_BUF_ENABLE     (1u << 31)

#define IGFX_TRANS_HTOTAL(p)        (0x60000u + (ULONG)(p) * 0x1000u)
#define IGFX_TRANS_DDI_FUNC_CTL(p)  (0x60400u + (ULONG)(p) * 0x1000u)
#define IGFX_TRANS_DDI_ENABLE       (1u << 31)
#define IGFX_TGL_TRANS_DDI_PORT_MASK (0xFu << 27)
#define IGFX_GLK_TRANS_DDI_PORT_MASK (0x7u << 28)
#define IGFX_PORT_A                 1u
#define IGFX_GLK_PORT_A             0u
#define IGFX_TRANS_DDI_MODE_MASK    (7u << 24)
#define IGFX_TRANS_DDI_MODE_HDMI    0u
#define IGFX_TRANS_DDI_MODE_DVI     1u
#define IGFX_TRANS_DDI_MODE_DP_SST  2u
#define IGFX_TRANS_DDI_MODE_DP_MST  3u

#define IGFX_HSW_AUD_CFG(p)         (0x65000u + (ULONG)(p) * 0x100u)
#define IGFX_HSW_AUD_M_CTS_EN(p)    (0x65028u + (ULONG)(p) * 0x100u)
#define IGFX_HSW_AUD_PIN_ELD_CP_VLD 0x650C0u
#define IGFX_AUD_FREQ_CNTRL         0x65900u
#define IGFX_AUD_CONFIG_BE          0x65EF0u
#define IGFX_HSW_AUD_CHICKENBIT     0x65F10u

#define IGFX_AUD_ELD_VALID(p)       ((1u << 0) << ((ULONG)(p) * 4u))
#define IGFX_AUD_CP_READY(p)        ((1u << 1) << ((ULONG)(p) * 4u))
#define IGFX_AUD_OUT_ENABLE(p)      ((1u << 2) << ((ULONG)(p) * 4u))
#define IGFX_AUD_INACTIVE(p)        ((1u << 3) << ((ULONG)(p) * 4u))

#define IGFX_AUD_CFG_N_INDEX_DP     (1u << 29)
#define IGFX_AUD_CFG_N_PROG_EN      (1u << 28)
#define IGFX_AUD_CFG_N_MASK         ((0xFFu << 20) | (0xFFFu << 4))
#define IGFX_AUD_CFG_N_VAL(n)       ((((ULONG)(n) >> 12) << 20) | (((ULONG)(n) & 0xFFFu) << 4))
#define IGFX_AUD_CFG_CLK_MASK       (0xFu << 16)
#define IGFX_AUD_CFG_DISABLE_NCTS   (1u << 3)
#define IGFX_AUD_M_PROG_EN          (1u << 20)
#define IGFX_AUD_M_INDEX            (1u << 21)
#define IGFX_AUD_FREQ_GEN12         ((2u << 14) | (1u << 4))
#define IGFX_AUD_FREQ_GLK           (1u << 4)
#define IGFX_AUD_FREQ_TGL_BROKEN    0x10u
#define IGFX_SKL_CODEC_WAKE         (1u << 15)

#define HDA_REBIOS_ICA_OFFSET       0x4F0u
#define HDA_REBIOS_ICA_SIG0         0x58464749u /* "IGFX" */
#define HDA_REBIOS_ICA_SIG1         0x52494452u /* "RDIR" */

typedef struct _HDANT4_OUT_CLIENT {
    PFILE_OBJECT   Owner;        /* NULL = slot free */
    BOOLEAN        Started;
    BOOLEAN        Paused;
    hdant4_fifo_t  Fifo;
    PUCHAR         FifoBuf;
    uint64_t       Pulled;       /* bytes handed to the mixer */
    uint64_t       Written;      /* bytes accepted from the client */
} HDANT4_OUT_CLIENT;

typedef struct _HDANT4_EXT {
    PDEVICE_OBJECT   DeviceObject;
    ULONG            PciBus;
    ULONG            PciSlot;
    USHORT           VendorId;
    USHORT           DeviceId;

    PVOID            MmioBase;
    ULONG            MmioLength;
    PKINTERRUPT      Interrupt;
    BOOLEAN          IrqConnected;

    /* Intel GPU HDMI/DP display audio state (lazy-initialized on first playback) */
    PVOID            GpuMmioBase;
    ULONG            GpuMmioLength;
    BOOLEAN          HdmiEnabled;
    BOOLEAN          ForceIgfxMmio;
    BOOLEAN          GpuIsGlk;
    LONG             GpuIgfxInitState; /* 0=uninit, 1=init, 2=ready */
    ULONG            GpuPipeCount;
    LONG             GpuPipes[4];
    ULONG            GpuPipeModes[4];
    ULONG            GpuHdmiClkRegs[4];
    ULONG            GpuPixelClocksKhz[4];

    /* Shared HDA hardware core */
    hda_dev_t        Core;
    KSPIN_LOCK       VerbLock;
    KSPIN_LOCK       RingLock;

    /* Software volume (Q15) for simultaneous Analog + HDMI volume control */
    BOOLEAN          SoftVolActive;
    volatile LONG    SoftGainL;
    volatile LONG    SoftGainR;
    volatile LONG    SoftMute;

    /* Output DMA & stream state */
    PUCHAR           OutDmaVa;
    uint64_t         OutDmaPhys;
    hdant4_ring_t    OutRing;           /* shared DMA ring, always 16-bit stereo */
    BOOLEAN          DmaRunning;
    BOOLEAN          DmaNeedsSetup;
    ULONG            HwRate;            /* hardware output rate; 0 = no output client open */
    USHORT           HwHdaFmt;
    HDANT4_OUT_CLIENT Out[HDANT4_MIX_MAX_CLIENTS];
    uint8_t          MixScratch[HDANT4_MIX_SCRATCH];
    ULONG            MixByWrite;        /* diagnostics */
    ULONG            MixByTick;
    ULONG            Starved;
    KMUTEX           StateMutex;        /* serialises output stream lifecycle at PASSIVE_LEVEL */

    /* Input (Capture) DMA & stream state */
    PUCHAR           InDmaVa;
    uint64_t         InDmaPhys;
    hdant4_ring_t    InRing;
    PFILE_OBJECT     InOwner;
    BOOLEAN          InOpen;
    BOOLEAN          InRunning;
    ULONG            InSampleRate;
    USHORT           InHdaFmt;

    /* DPCs & 10 ms backup timer */
    KDPC             StreamDpc;
    KDPC             UnsolDpc;
    KDPC             TimerDpc;
    KTIMER           BackupTimer;
    volatile LONG    Stopping;
    volatile LONG    ActiveDpcs;
} HDANT4_EXT, *PHDANT4_EXT;

static PDEVICE_OBJECT g_HdaNt4DevObj = NULL;

/* =========================================================================
 * PCI Config Space & Registry Helpers
 * ========================================================================= */
static ULONG HdaNt4MakeSlot(ULONG dev, ULONG func) {
    return (dev & 0x1Fu) | ((func & 0x07u) << 5);
}

static ULONG HdaNt4PciRead32(ULONG bus, ULONG slot, ULONG offset) {
    ULONG val = 0xFFFFFFFFu;
    if (HalGetBusDataByOffset(4u /* PCIConfiguration */, bus, slot, &val,
                              offset & 0xFCu, sizeof(val)) != sizeof(val)) {
        return 0xFFFFFFFFu;
    }
    return val;
}

static VOID HdaNt4PciWrite8(ULONG bus, ULONG slot, ULONG offset, UCHAR val) {
    HalSetBusDataByOffset(4u, bus, slot, &val, offset, sizeof(val));
}

static VOID HdaNt4PciWrite16(ULONG bus, ULONG slot, ULONG offset, USHORT val) {
    HalSetBusDataByOffset(4u, bus, slot, &val, offset, sizeof(val));
}

static UCHAR HdaNt4PciRead8(ULONG bus, ULONG slot, ULONG offset) {
    UCHAR val = 0xFFu;
    HalGetBusDataByOffset(4u, bus, slot, &val, offset, sizeof(val));
    return val;
}

static USHORT HdaNt4PciRead16(ULONG bus, ULONG slot, ULONG offset) {
    USHORT val = 0xFFFFu;
    HalGetBusDataByOffset(4u, bus, slot, &val, offset, sizeof(val));
    return val;
}

static BOOLEAN HdaNt4ReadParamFlag(PCWSTR ValueName) {
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING keyPath, valName;
    HANDLE hKey = NULL;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 16];
    PKEY_VALUE_PARTIAL_INFORMATION kv = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    ULONG resLen = 0;
    BOOLEAN on = FALSE;

    RtlInitUnicodeString(&keyPath,
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\hdant4\\Parameters");
    InitializeObjectAttributes(&oa, &keyPath, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateKey(&hKey, KEY_READ, &oa, 0, NULL, 0, NULL))) {
        return FALSE;
    }
    RtlInitUnicodeString(&valName, ValueName);
    if (NT_SUCCESS(ZwQueryValueKey(hKey, &valName, KeyValuePartialInformation,
                                   buf, sizeof(buf), &resLen))) {
        if (kv->Type == REG_DWORD && kv->DataLength >= sizeof(ULONG)) {
            on = (*(ULONG *)kv->Data != 0u) ? TRUE : FALSE;
        }
    }
    ZwClose(hKey);
    return on;
}

static VOID HdaNt4WriteDiagDword(PCWSTR ValueName, ULONG Value) {
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING keyPath, valName;
    HANDLE hKey = NULL;

    RtlInitUnicodeString(&keyPath,
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\hdant4\\Parameters");
    InitializeObjectAttributes(&oa, &keyPath, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateKey(&hKey, KEY_WRITE, &oa, 0, NULL, 0, NULL))) {
        return;
    }
    RtlInitUnicodeString(&valName, ValueName);
    ZwSetValueKey(hKey, &valName, 0, REG_DWORD, &Value, sizeof(Value));
    ZwClose(hKey);
}

static VOID HdaNt4PciEnableAndDisableMsi(ULONG bus, ULONG slot) {
    USHORT cmd = HdaNt4PciRead16(bus, slot, 0x04u);
    USHORT status = HdaNt4PciRead16(bus, slot, 0x06u);
    USHORT want = (USHORT)((cmd | 0x0006u) & (USHORT)~0x0400u);
    UCHAR cap;
    ULONG hops = 0u;

    if (want != cmd) {
        HdaNt4PciWrite16(bus, slot, 0x04u, want);
    }
    if (!(status & 0x0010u)) {
        return;
    }
    cap = (UCHAR)(HdaNt4PciRead8(bus, slot, 0x34u) & 0xFCu);
    while (cap >= 0x40u && hops++ < 48u) {
        UCHAR cid = HdaNt4PciRead8(bus, slot, cap);
        UCHAR nxt = HdaNt4PciRead8(bus, slot, cap + 1u);
        if (cid == 0x05u) {
            USHORT mctl = HdaNt4PciRead16(bus, slot, cap + 2u);
            if (mctl & 0x0001u) {
                HdaNt4PciWrite16(bus, slot, cap + 2u, (USHORT)(mctl & ~0x0001u));
            }
        } else if (cid == 0x11u) {
            USHORT mxctl = HdaNt4PciRead16(bus, slot, cap + 2u);
            if (mxctl & 0x8000u) {
                HdaNt4PciWrite16(bus, slot, cap + 2u, (USHORT)(mxctl & ~0x8000u));
            }
        }
        if (nxt == 0u || (nxt & 0xFCu) == cap) {
            break;
        }
        cap = (UCHAR)(nxt & 0xFCu);
    }
}

static VOID HdaNt4SetMiscbdcge(PHDANT4_EXT ext, BOOLEAN enable) {
    UCHAR cgctl;
    if (!ext || ext->VendorId != 0x8086u)
        return;
    cgctl = HdaNt4PciRead8(ext->PciBus, ext->PciSlot, HDA_PCI_CGCTL);
    if (enable)
        cgctl |= (UCHAR)HDA_PCI_CGCTL_MISCBDCGE;
    else
        cgctl &= (UCHAR)~HDA_PCI_CGCTL_MISCBDCGE;
    HdaNt4PciWrite8(ext->PciBus, ext->PciSlot, HDA_PCI_CGCTL, cgctl);
}

static BOOLEAN HdaNt4FindPciHda(
    PULONG OutBus, PULONG OutSlot, PUSHORT OutVid, PUSHORT OutDid,
    PULONG OutBar0, PUCHAR OutIrqLine)
{
    ULONG bus, dev, func;
    BOOLEAN haveGeneric = FALSE;
    ULONG gBus = 0, gSlot = 0, gBar0 = 0;
    USHORT gVid = 0, gDid = 0;
    UCHAR gIrq = 0;

    for (bus = 0; bus < 8u; bus++) {
        for (dev = 0; dev < 32u; dev++) {
            ULONG maxFunc = 1u;
            for (func = 0; func < maxFunc; func++) {
                ULONG slot = HdaNt4MakeSlot(dev, func);
                ULONG id = HdaNt4PciRead32(bus, slot, 0x00u);
                USHORT vid, did;
                ULONG cls, rawBar0, bar0;
                UCHAR baseCls, subCls, hdrType, irq;

                if (id == 0xFFFFFFFFu || id == 0u) {
                    if (func == 0u) break;
                    continue;
                }
                if (func == 0u) {
                    hdrType = HdaNt4PciRead8(bus, slot, 0x0Eu);
                    if (hdrType & 0x80u) maxFunc = 8u;
                }
                vid = (USHORT)(id & 0xFFFFu);
                did = (USHORT)(id >> 16);
                cls = HdaNt4PciRead32(bus, slot, 0x08u);
                baseCls = (UCHAR)(cls >> 24);
                subCls  = (UCHAR)(cls >> 16);
                if (baseCls != 0x04u || subCls != 0x03u) {
                    continue;
                }
                rawBar0 = HdaNt4PciRead32(bus, slot, 0x10u);
                if (rawBar0 & 0x01u) continue; /* I/O BAR invalid for HDA */
                if ((rawBar0 & 0x06u) == 0x04u) {
                    if (HdaNt4PciRead32(bus, slot, 0x14u) != 0u) {
                        continue; /* > 4 GiB BAR unsupported on x86 NT 4.0 */
                    }
                }
                bar0 = rawBar0 & ~0x0Fu;
                if (bar0 == 0u || bar0 == 0xFFFFFFF0u) continue;
                irq = HdaNt4PciRead8(bus, slot, 0x3Cu);

                /* Prefer Radxa X2L (8086:3198) or LattePanda Iota (8086:54C8) */
                if (vid == 0x8086u && (did == 0x3198u || did == 0x54C8u)) {
                    *OutBus = bus;
                    *OutSlot = slot;
                    *OutVid = vid;
                    *OutDid = did;
                    *OutBar0 = bar0;
                    *OutIrqLine = irq;
                    return TRUE;
                }
                if (!haveGeneric) {
                    haveGeneric = TRUE;
                    gBus = bus; gSlot = slot; gVid = vid; gDid = did;
                    gBar0 = bar0; gIrq = irq;
                }
            }
        }
    }

    if (haveGeneric) {
        *OutBus = gBus;
        *OutSlot = gSlot;
        *OutVid = gVid;
        *OutDid = gDid;
        *OutBar0 = gBar0;
        *OutIrqLine = gIrq;
        return TRUE;
    }
    return FALSE;
}

/* =========================================================================
 * Lazy ReBIOS-Safe Intel GPU (00:02.0) HDMI/DP Audio Display Setup
 * ========================================================================= */
static ULONG HdaNt4IgfxHdmiGetN(ULONG pixClockKhz, ULONG rateHz) {
    if (pixClockKhz == 297000u) {
        switch (rateHz) {
        case 32000u:  return 3072u;
        case 44100u:  return 4704u;
        case 48000u:  return 5120u;
        case 88200u:  return 9408u;
        case 96000u:  return 10240u;
        case 176400u: return 18816u;
        case 192000u: return 20480u;
        default:      return 0u;
        }
    }
    if (pixClockKhz == 594000u) {
        switch (rateHz) {
        case 32000u:  return 3072u;
        case 44100u:  return 9408u;
        case 48000u:  return 6144u;
        case 88200u:  return 18816u;
        case 96000u:  return 12288u;
        case 176400u: return 37632u;
        case 192000u: return 24576u;
        default:      return 0u;
        }
    }
    return 0u;
}

static VOID HdaNt4IgfxSetAudioRate(PHDANT4_EXT ext, ULONG rateHz) {
    ULONG idx;
    if (!ext || !ext->GpuMmioBase || ext->GpuPipeCount == 0u)
        return;

    for (idx = 0; idx < ext->GpuPipeCount && idx < 4u; idx++) {
        LONG pipe = ext->GpuPipes[idx];
        ULONG cfg, mcts;
        if (pipe < 0) continue;

        cfg = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_CFG(pipe)));
        if (cfg == 0xFFFFFFFFu) continue;

        if (ext->GpuPipeModes[idx] == IGFX_TRANS_DDI_MODE_DP_SST ||
            ext->GpuPipeModes[idx] == IGFX_TRANS_DDI_MODE_DP_MST) {
            cfg &= ~(IGFX_AUD_CFG_N_INDEX_DP | IGFX_AUD_CFG_CLK_MASK |
                     IGFX_AUD_CFG_N_MASK | IGFX_AUD_CFG_N_PROG_EN | IGFX_AUD_CFG_DISABLE_NCTS);
            cfg |= IGFX_AUD_CFG_N_INDEX_DP;
            w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_CFG(pipe)), cfg);
        } else {
            ULONG n = HdaNt4IgfxHdmiGetN(ext->GpuPixelClocksKhz[idx], rateHz);
            cfg &= ~(IGFX_AUD_CFG_N_INDEX_DP | IGFX_AUD_CFG_CLK_MASK |
                     IGFX_AUD_CFG_N_PROG_EN | IGFX_AUD_CFG_DISABLE_NCTS);
            cfg |= ext->GpuHdmiClkRegs[idx];
            if (n != 0u) {
                cfg &= ~IGFX_AUD_CFG_N_MASK;
                cfg |= IGFX_AUD_CFG_N_VAL(n) | IGFX_AUD_CFG_N_PROG_EN;
            }
            w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_CFG(pipe)), cfg);

            mcts = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_M_CTS_EN(pipe)));
            if (mcts != 0xFFFFFFFFu) {
                mcts &= ~(IGFX_AUD_M_PROG_EN | IGFX_AUD_M_INDEX);
                w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_M_CTS_EN(pipe)), mcts);
            }
        }
    }
}

static VOID HdaNt4IgfxCodecWakeOverride(PHDANT4_EXT ext, BOOLEAN enable) {
    ULONG ck;
    if (!ext || !ext->GpuMmioBase)
        return;
    ck = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_CHICKENBIT));
    if (ck == 0xFFFFFFFFu)
        return;
    w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_CHICKENBIT), ck & ~IGFX_SKL_CODEC_WAKE);
    osal_mdelay(1);
    if (enable) {
        w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_CHICKENBIT), ck | IGFX_SKL_CODEC_WAKE);
        osal_mdelay(1);
    }
}

static BOOLEAN HdaNt4IsRebiosVbiosAtC000(VOID) {
    PHYSICAL_ADDRESS phys;
    PUCHAR rom;
    ULONG i;
    BOOLEAN found = FALSE;

    phys.QuadPart = 0x000C0000LL;
    rom = (PUCHAR)MmMapIoSpace(phys, 0x30000u, MmNonCached);
    if (!rom)
        return FALSE;

    for (i = 0; i <= (0x30000u - 6u); i++) {
        if (rom[i] == 'R' && rom[i + 1u] == 'e' && rom[i + 2u] == 'B' &&
            rom[i + 3u] == 'I' && rom[i + 4u] == 'O' && rom[i + 5u] == 'S') {
            found = TRUE;
            break;
        }
    }
    MmUnmapIoSpace(rom, 0x30000u);
    return found;
}

static BOOLEAN HdaNt4IsRebiosDirectReady(VOID) {
    PHYSICAL_ADDRESS phys;
    PVOID p0;
    ULONG sig0, sig1;

    phys.QuadPart = 0LL;
    p0 = MmMapIoSpace(phys, 0x1000u, MmCached);
    if (!p0)
        return FALSE;

    sig0 = w98_read32(p0, HDA_REBIOS_ICA_OFFSET);
    sig1 = w98_read32(p0, HDA_REBIOS_ICA_OFFSET + 4u);
    MmUnmapIoSpace(p0, 0x1000u);
    return (sig0 == HDA_REBIOS_ICA_SIG0 && sig1 == HDA_REBIOS_ICA_SIG1) ? TRUE : FALSE;
}

static VOID HdaNt4IgfxPowerUp(PHDANT4_EXT ext) {
    ULONG gpuSlot = HdaNt4MakeSlot(2u, 0u);
    ULONG id, cmd, rawBar0, bar0;
    USHORT vid, did;
    PHYSICAL_ADDRESS phys;
    ULONG pw, dc, pinctl, freq, i;
    int timeout;

    ext->GpuPipeCount = 0u;
    for (i = 0; i < 4u; i++) {
        ext->GpuPipes[i] = -1;
        ext->GpuPipeModes[i] = IGFX_TRANS_DDI_MODE_HDMI;
        ext->GpuHdmiClkRegs[i] = (9u << 16);
        ext->GpuPixelClocksKhz[i] = 148500u;
    }

    id = HdaNt4PciRead32(0u, gpuSlot, 0x00u);
    vid = (USHORT)(id & 0xFFFFu);
    did = (USHORT)(id >> 16);
    if (vid != 0x8086u)
        return;

    if ((did & 0xFF00u) == 0x3100u) {
        ext->GpuIsGlk = TRUE;
    } else if ((did & 0xFF00u) == 0x4600u || (did & 0xFF00u) == 0x9A00u || (did & 0xFF00u) == 0xA700u) {
        ext->GpuIsGlk = FALSE;
    } else {
        return;
    }

    cmd = HdaNt4PciRead32(0u, gpuSlot, 0x04u);
    if (!(cmd & 0x0002u))
        return;

    rawBar0 = HdaNt4PciRead32(0u, gpuSlot, 0x10u);
    bar0 = rawBar0 & ~0x0Fu;
    if (bar0 == 0u || bar0 == 0xFFFFFFF0u)
        return;
    if ((rawBar0 & 0x06u) == 0x04u && HdaNt4PciRead32(0u, gpuSlot, 0x14u) != 0u)
        return;

    phys.QuadPart = (LONGLONG)(bar0 + IGFX_MMIO_WIN_BASE);
    ext->GpuMmioLength = IGFX_MMIO_WIN_SIZE;
    ext->GpuMmioBase = MmMapIoSpace(phys, ext->GpuMmioLength, MmNonCached);
    if (!ext->GpuMmioBase) {
        ext->GpuMmioLength = 0u;
        return;
    }

    pw = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_PWR_WELL_CTL2));
    if (pw == 0xFFFFFFFFu) {
        MmUnmapIoSpace(ext->GpuMmioBase, ext->GpuMmioLength);
        ext->GpuMmioBase = NULL;
        ext->GpuMmioLength = 0u;
        return;
    }

    dc = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_DC_STATE_EN));
    if (dc != 0xFFFFFFFFu && (dc & IGFX_DC_STATE_EN_MASK) != 0u) {
        w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_DC_STATE_EN), dc & ~IGFX_DC_STATE_EN_MASK);
        osal_udelay(100);
    }

    {
        ULONG pwReq   = ext->GpuIsGlk ? IGFX_GLK_PW_CTL_REQ_PW2   : IGFX_PW_CTL_REQ_PW2;
        ULONG pwState = ext->GpuIsGlk ? IGFX_GLK_PW_CTL_STATE_PW2 : IGFX_PW_CTL_STATE_PW2;
        if (!(pw & pwState)) {
            w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_PWR_WELL_CTL2), pw | pwReq);
            timeout = 100;
            while (!(w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_PWR_WELL_CTL2)) & pwState) &&
                   timeout-- > 0) {
                osal_udelay(100);
            }
        }
    }

    if (!ext->GpuIsGlk) {
        pinctl = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_AUD_PIN_BUF_CTL));
        if (pinctl != 0xFFFFFFFFu && !(pinctl & IGFX_AUD_PIN_BUF_ENABLE)) {
            w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_AUD_PIN_BUF_CTL), pinctl | IGFX_AUD_PIN_BUF_ENABLE);
        }
    }

    freq = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_AUD_FREQ_CNTRL));
    if (ext->GpuIsGlk) {
        if (freq == 0u) {
            w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_AUD_FREQ_CNTRL), IGFX_AUD_FREQ_GLK);
        }
    } else if (freq == 0u || freq == IGFX_AUD_FREQ_TGL_BROKEN) {
        w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_AUD_FREQ_CNTRL), IGFX_AUD_FREQ_GEN12);
    }
}

static VOID HdaNt4IgfxConfigurePipes(PHDANT4_EXT ext) {
    ULONG vld;
    LONG pipe;
    ULONG nonEdpCount = 0u, candCount = 0u, i;
    LONG candPipes[4];
    ULONG candModes[4], candClkRegs[4], candPixClks[4], candPorts[4];
    LONG maxPipes;
    ULONG edpPort;

    if (!ext || !ext->GpuMmioBase)
        return;

    ext->GpuPipeCount = 0u;
    maxPipes = ext->GpuIsGlk ? 3 : 4;
    edpPort  = ext->GpuIsGlk ? IGFX_GLK_PORT_A : IGFX_PORT_A;

    for (pipe = 0; pipe < maxPipes; pipe++) {
        ULONG ctl = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_TRANS_DDI_FUNC_CTL(pipe)));
        if (ctl == 0xFFFFFFFFu) continue;
        if (ctl & IGFX_TRANS_DDI_ENABLE) {
            ULONG mode = (ctl & IGFX_TRANS_DDI_MODE_MASK) >> 24;
            ULONG port = ext->GpuIsGlk
                ? ((ctl & IGFX_GLK_TRANS_DDI_PORT_MASK) >> 28)
                : ((ctl & IGFX_TGL_TRANS_DDI_PORT_MASK) >> 27);
            ULONG ht = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_TRANS_HTOTAL(pipe)));
            ULONG htotal = ((ht >> 16) & 0x1FFFu) + 1u;
            ULONG hact   = (ht & 0xFFFFu) + 1u;
            ULONG clkReg, pixClk;

            if (mode == IGFX_TRANS_DDI_MODE_DVI)
                continue;

            if (htotal == 4400u || hact >= 3840u) {
                clkReg = (13u << 16);
                pixClk = 594000u;
            } else if (htotal == 1650u || hact == 1280u) {
                clkReg = (7u << 16);
                pixClk = 74250u;
            } else if (htotal == 800u || hact == 640u) {
                clkReg = (1u << 16);
                pixClk = 25200u;
            } else {
                clkReg = (9u << 16);
                pixClk = 148500u;
            }

            if (port != edpPort) nonEdpCount++;
            candPipes[candCount]   = pipe;
            candModes[candCount]   = mode;
            candClkRegs[candCount] = clkReg;
            candPixClks[candCount] = pixClk;
            candPorts[candCount]   = port;
            candCount++;
        }
    }

    for (i = 0; i < candCount; i++) {
        if (nonEdpCount > 0u && candPorts[i] == edpPort &&
            (candModes[i] == IGFX_TRANS_DDI_MODE_DP_SST || candModes[i] == IGFX_TRANS_DDI_MODE_DP_MST)) {
            continue;
        }
        ext->GpuPipes[ext->GpuPipeCount]          = candPipes[i];
        ext->GpuPipeModes[ext->GpuPipeCount]      = candModes[i];
        ext->GpuHdmiClkRegs[ext->GpuPipeCount]    = candClkRegs[i];
        ext->GpuPixelClocksKhz[ext->GpuPipeCount] = candPixClks[i];
        ext->GpuPipeCount++;
    }

    if (ext->GpuPipeCount == 0u)
        return;

    vld = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_PIN_ELD_CP_VLD));
    if (vld == 0xFFFFFFFFu)
        return;

    for (i = 0; i < ext->GpuPipeCount; i++) {
        pipe = ext->GpuPipes[i];
        if (!ext->GpuIsGlk &&
            (ext->GpuPipeModes[i] == IGFX_TRANS_DDI_MODE_DP_SST ||
             ext->GpuPipeModes[i] == IGFX_TRANS_DDI_MODE_DP_MST)) {
            ULONG be = w98_read32(ext->GpuMmioBase, IGFX_REG(IGFX_AUD_CONFIG_BE));
            if (be != 0xFFFFFFFFu) {
                be |= (1u << (24 + (ULONG)pipe));
                w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_AUD_CONFIG_BE), be);
            }
        }
        vld &= ~(IGFX_AUD_INACTIVE(pipe) | IGFX_AUD_CP_READY(pipe) | IGFX_AUD_ELD_VALID(pipe));
        vld |= IGFX_AUD_OUT_ENABLE(pipe);
        w98_write32(ext->GpuMmioBase, IGFX_REG(IGFX_HSW_AUD_PIN_ELD_CP_VLD), vld);
        osal_mdelay(17);
    }

    HdaNt4IgfxSetAudioRate(ext, 48000u);
}

static VOID HdaNt4EnsureIgfxReady(PHDANT4_EXT ext) {
    KIRQL oldIrql;

    if (!ext || !ext->HdmiEnabled || (*(volatile LONG *)&ext->GpuIgfxInitState) == 2)
        return;
    if (InterlockedExchange(&ext->GpuIgfxInitState, 1) != 0)
        return;

    if (HdaNt4IsRebiosVbiosAtC000() && !ext->ForceIgfxMmio && !HdaNt4IsRebiosDirectReady()) {
        InterlockedExchange(&ext->GpuIgfxInitState, 0);
        return;
    }

    HdaNt4IgfxPowerUp(ext);
    if (ext->GpuMmioBase) {
        if (!ext->Core.hdmi.found) {
            HdaNt4IgfxCodecWakeOverride(ext, TRUE);
            osal_mdelay(2);
            HdaNt4IgfxCodecWakeOverride(ext, FALSE);
            osal_mdelay(2);

            KeAcquireSpinLock(&ext->VerbLock, &oldIrql);
            hda_probe_hdmi_late(&ext->Core);
            KeReleaseSpinLock(&ext->VerbLock, oldIrql);
        }

        HdaNt4IgfxConfigurePipes(ext);

        if (ext->Core.hdmi.found && ext->GpuPipeCount > 0u) {
            uint8_t isDp = (ext->GpuPipeModes[0] == IGFX_TRANS_DDI_MODE_DP_SST ||
                            ext->GpuPipeModes[0] == IGFX_TRANS_DDI_MODE_DP_MST) ? 1u : 0u;
            uint8_t p;
            KeAcquireSpinLock(&ext->VerbLock, &oldIrql);
            for (p = 0; p < ext->Core.hdmi.num_paths; p++) {
                ext->Core.hdmi.paths[p].is_dp = isDp;
            }
            KeReleaseSpinLock(&ext->VerbLock, oldIrql);
        }
    }

    HdaNt4WriteDiagDword(L"DiagHdmi", ext->Core.hdmi.found ? ext->Core.hdmi.vendor_id : 0u);
    HdaNt4WriteDiagDword(L"DiagPipes", ext->GpuPipeCount);
    InterlockedExchange(&ext->GpuIgfxInitState, 2);
}

/* =========================================================================
 * Volume & Stream Start/Stop Synchronization
 * ========================================================================= */
static VOID HdaNt4RefreshSoftGain(PHDANT4_EXT ext) {
    int32_t lo = 0, hi = 0;
    uint32_t step = 0;
    LONG gl, gr;

    hda_get_output_vol_range(&ext->Core, &lo, &hi, &step);
    gl = (ext->Core.out_vol_l <= lo) ? 0L : (LONG)hda_ks_db_to_q15(ext->Core.out_vol_l);
    gr = (ext->Core.out_vol_r <= lo) ? 0L : (LONG)hda_ks_db_to_q15(ext->Core.out_vol_r);
    ext->SoftGainL = gl;
    ext->SoftGainR = gr;
    ext->SoftMute  = ext->Core.out_mute ? 1L : 0L;
}

typedef struct _HDANT4_SYNC_CTX {
    PHDANT4_EXT   Ext;
    hda_stream_t *Stream;
} HDANT4_SYNC_CTX;

static BOOLEAN NTAPI HdaNt4StreamStartSync(PVOID Context) {
    HDANT4_SYNC_CTX *ctx = (HDANT4_SYNC_CTX *)Context;
    if (ctx && ctx->Ext && ctx->Stream) {
        hda_stream_start(&ctx->Ext->Core, ctx->Stream);
    }
    return TRUE;
}

static BOOLEAN NTAPI HdaNt4StreamStopSync(PVOID Context) {
    HDANT4_SYNC_CTX *ctx = (HDANT4_SYNC_CTX *)Context;
    if (ctx && ctx->Ext && ctx->Ext->MmioBase && ctx->Stream) {
        hda_stream_t *s = ctx->Stream;
        ULONG intctl;
        s->running = 0;
        intctl = w98_read32(ctx->Ext->MmioBase, HDA_REG_INTCTL);
        w98_write32(ctx->Ext->MmioBase, HDA_REG_INTCTL, intctl & ~(1u << s->index));
        w98_write8(ctx->Ext->MmioBase, s->sd_offset + HDA_SD_CTL, 0u);
        w98_write8(ctx->Ext->MmioBase, s->sd_offset + HDA_SD_STS, HDA_SD_STS_INT_MASK);
        (void)w98_read32(ctx->Ext->MmioBase, HDA_REG_INTSTS);
    }
    return TRUE;
}

static VOID HdaNt4SyncStreamStart(PHDANT4_EXT ext, hda_stream_t *stream) {
    if (!ext || !ext->MmioBase || !stream) return;
    if (ext->IrqConnected && ext->Interrupt) {
        HDANT4_SYNC_CTX ctx;
        ctx.Ext = ext;
        ctx.Stream = stream;
        KeSynchronizeExecution(ext->Interrupt, HdaNt4StreamStartSync, &ctx);
    } else {
        hda_stream_start(&ext->Core, stream);
    }
}

static VOID HdaNt4SyncStreamStop(PHDANT4_EXT ext, hda_stream_t *stream) {
    if (!ext || !ext->MmioBase || !stream) return;
    if (ext->IrqConnected && ext->Interrupt) {
        HDANT4_SYNC_CTX ctx;
        ULONG timeout = 100u;
        ctx.Ext = ext;
        ctx.Stream = stream;
        KeSynchronizeExecution(ext->Interrupt, HdaNt4StreamStopSync, &ctx);
        while ((w98_read8(ext->MmioBase, stream->sd_offset + HDA_SD_CTL) & HDA_SD_CTL_RUN) && timeout--) {
            osal_udelay(10);
        }
        w98_write8(ext->MmioBase, stream->sd_offset + HDA_SD_STS, HDA_SD_STS_INT_MASK);
        (void)w98_read32(ext->MmioBase, HDA_REG_INTSTS);
    } else {
        hda_stream_stop(&ext->Core, stream);
    }
}

/* =========================================================================
 * ISR, Stream DPC, Backup Timer DPC, and Unsol Jack-Sense DPC
 * ========================================================================= */
static VOID HdaNt4ArmBackupTimer(PHDANT4_EXT ext) {
    LARGE_INTEGER due;
    if (!ext || ext->Stopping) return;
    due.QuadPart = HDA_TIMER_PERIOD_100NS;
    KeSetTimer(&ext->BackupTimer, due, &ext->TimerDpc);
}

static HDANT4_OUT_CLIENT *HdaNt4FindClient(PHDANT4_EXT ext, PFILE_OBJECT owner) {
    ULONG i;
    if (!owner) return NULL;
    for (i = 0; i < HDANT4_MIX_MAX_CLIENTS; i++) {
        if (ext->Out[i].Owner == owner) return &ext->Out[i];
    }
    return NULL;
}

static ULONG HdaNt4CountClients(PHDANT4_EXT ext) {
    ULONG i, n = 0;
    for (i = 0; i < HDANT4_MIX_MAX_CLIENTS; i++) {
        if (ext->Out[i].Owner) n++;
    }
    return n;
}

/* RingLock held. */
static BOOLEAN HdaNt4AnyActiveLocked(PHDANT4_EXT ext) {
    ULONG i;
    for (i = 0; i < HDANT4_MIX_MAX_CLIENTS; i++) {
        if (ext->Out[i].Owner && ext->Out[i].Started && !ext->Out[i].Paused) return TRUE;
    }
    return FALSE;
}

/* RingLock held: bytes the client has handed over that the hardware has already played. */
static uint64_t HdaNt4ClientPlayedLocked(PHDANT4_EXT ext, const HDANT4_OUT_CLIENT *c) {
    uint32_t q = ext->OutRing.buffered;
    q -= (ext->OutRing.skip_hw_bytes < q) ? ext->OutRing.skip_hw_bytes : q;
    return hdant4_client_played(c->Pulled, q);
}

/*
 * RingLock held. Sum every started client's FIFO into the DMA ring, keeping the
 * ring about HDANT4_MIX_TARGET bytes ahead of the hardware.
 */
static VOID HdaNt4MixLocked(PHDANT4_EXT ext, BOOLEAN fromTick) {
    uint32_t avail = 0u, n;
    ULONG i;
    int32_t gl = 32768, gr = 32768;
    uint8_t mute = 0u;

    if (!ext->OutDmaVa || ext->DmaNeedsSetup)
        return;
    for (i = 0; i < HDANT4_MIX_MAX_CLIENTS; i++) {
        const HDANT4_OUT_CLIENT *c = &ext->Out[i];
        if (c->Owner && c->Started && !c->Paused && c->Fifo.count > avail) avail = c->Fifo.count;
    }
    n = hdant4_mix_plan(ext->OutRing.buffered, hdant4_ring_out_free(&ext->OutRing),
                        avail, (uint32_t)sizeof(ext->MixScratch));
    if (n == 0u)
        return;

    if (fromTick) ext->MixByTick++; else ext->MixByWrite++;
    RtlZeroMemory(ext->MixScratch, n);
    for (i = 0; i < HDANT4_MIX_MAX_CLIENTS; i++) {
        HDANT4_OUT_CLIENT *c = &ext->Out[i];
        if (c->Owner && c->Started && !c->Paused) {
            c->Pulled += hdant4_fifo_mix_into(&c->Fifo, c->FifoBuf, ext->MixScratch, n);
        }
    }
    if (ext->SoftVolActive) {
        gl   = (int32_t)ext->SoftGainL;
        gr   = (int32_t)ext->SoftGainR;
        mute = (ext->SoftMute != 0) ? 1u : 0u;
    }
    hdant4_ring_out_write(&ext->OutRing, ext->OutDmaVa, ext->MixScratch, n,
                          ext->DmaRunning ? 1u : 0u, gl, gr, mute);
}

static VOID HdaNt4AdvanceStreamsLocked(PHDANT4_EXT ext) {
    if (ext->DmaRunning && ext->OutDmaVa) {
        uint32_t lpib = hda_stream_get_lpib(&ext->Core, &ext->Core.out_stream);
        hdant4_ring_out_advance(&ext->OutRing, ext->OutDmaVa, lpib);
        if (ext->OutRing.buffered == 0u && HdaNt4AnyActiveLocked(ext)) ext->Starved++;
    }
    HdaNt4MixLocked(ext, TRUE);
    if (ext->InRunning && ext->InDmaVa) {
        uint32_t lpib = hda_stream_get_lpib(&ext->Core, &ext->Core.in_stream);
        hdant4_ring_in_advance(&ext->InRing, lpib);
    }
}

static VOID NTAPI HdaNt4StreamDpc(
    PKDPC Dpc, PVOID DeferredContext, PVOID SysArg1, PVOID SysArg2)
{
    PHDANT4_EXT ext = (PHDANT4_EXT)DeferredContext;
    KIRQL oldIrql;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SysArg1);
    UNREFERENCED_PARAMETER(SysArg2);

    if (!ext || ext->Stopping || !ext->MmioBase)
        return;

    InterlockedIncrement(&ext->ActiveDpcs);
    if (!ext->Stopping && ext->MmioBase) {
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        HdaNt4AdvanceStreamsLocked(ext);
        KeReleaseSpinLock(&ext->RingLock, oldIrql);
    }
    InterlockedDecrement(&ext->ActiveDpcs);
}

static VOID NTAPI HdaNt4TimerDpc(
    PKDPC Dpc, PVOID DeferredContext, PVOID SysArg1, PVOID SysArg2)
{
    PHDANT4_EXT ext = (PHDANT4_EXT)DeferredContext;
    KIRQL oldIrql;
    BOOLEAN keepRunning = FALSE;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SysArg1);
    UNREFERENCED_PARAMETER(SysArg2);

    if (!ext || ext->Stopping || !ext->MmioBase)
        return;

    InterlockedIncrement(&ext->ActiveDpcs);
    if (!ext->Stopping && ext->MmioBase) {
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        HdaNt4AdvanceStreamsLocked(ext);
        keepRunning = (ext->DmaRunning || ext->InRunning) ? TRUE : FALSE;
        KeReleaseSpinLock(&ext->RingLock, oldIrql);
        if (keepRunning && !ext->Stopping) {
            HdaNt4ArmBackupTimer(ext);
        }
    }
    InterlockedDecrement(&ext->ActiveDpcs);
}

static VOID NTAPI HdaNt4UnsolDpc(
    PKDPC Dpc, PVOID DeferredContext, PVOID SysArg1, PVOID SysArg2)
{
    PHDANT4_EXT ext = (PHDANT4_EXT)DeferredContext;
    KIRQL oldIrql;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SysArg1);
    UNREFERENCED_PARAMETER(SysArg2);

    if (!ext || ext->Stopping || !ext->MmioBase)
        return;

    InterlockedIncrement(&ext->ActiveDpcs);
    if (!ext->Stopping && ext->MmioBase) {
        KeAcquireSpinLock(&ext->VerbLock, &oldIrql);
        hda_process_unsol(&ext->Core);
        KeReleaseSpinLock(&ext->VerbLock, oldIrql);
    }
    InterlockedDecrement(&ext->ActiveDpcs);
}

static BOOLEAN HdaNt4IsrHandleStream(PHDANT4_EXT ext, hda_stream_t *stream) {
    uint8_t sts = hda_stream_read_sts(&ext->Core, stream);
    hda_stream_ack_sts(&ext->Core, stream, HDA_SD_STS_INT_MASK);
    if (!stream->running || (sts & HDA_SD_STS_DESE)) {
        ULONG intctl;
        w98_write8(ext->MmioBase, stream->sd_offset + HDA_SD_CTL, 0u);
        intctl = w98_read32(ext->MmioBase, HDA_REG_INTCTL);
        w98_write32(ext->MmioBase, HDA_REG_INTCTL, intctl & ~(1u << stream->index));
        hda_stream_ack_sts(&ext->Core, stream, HDA_SD_STS_INT_MASK);
        stream->running = 0;
        return FALSE;
    }
    return (sts & HDA_SD_STS_BCIS) ? TRUE : FALSE;
}

static BOOLEAN NTAPI HdaNt4Isr(PKINTERRUPT Interrupt, PVOID ServiceContext) {
    PHDANT4_EXT ext = (PHDANT4_EXT)ServiceContext;
    ULONG intsts, outMask, inMask, extraStreams;
    BOOLEAN queueStream = FALSE;
    UNREFERENCED_PARAMETER(Interrupt);

    if (!ext || !ext->MmioBase || ext->Stopping)
        return FALSE;

    intsts = w98_read32(ext->MmioBase, HDA_REG_INTSTS);
    if (intsts == 0xFFFFFFFFu || !(intsts & HDA_INTSTS_GIS))
        return FALSE;

    outMask = (1u << ext->Core.out_stream.index);
    inMask  = (1u << ext->Core.in_stream.index);

    if (intsts & outMask) {
        if (HdaNt4IsrHandleStream(ext, &ext->Core.out_stream))
            queueStream = TRUE;
    }
    if (intsts & inMask) {
        if (HdaNt4IsrHandleStream(ext, &ext->Core.in_stream))
            queueStream = TRUE;
    }

    extraStreams = (intsts & 0x3FFFFFFFu) & ~(outMask | inMask);
    if (extraStreams) {
        ULONG total = (ULONG)ext->Core.num_iss + (ULONG)ext->Core.num_oss + (ULONG)ext->Core.num_bss;
        ULONG s;
        if (total > 30u) total = 30u;
        for (s = 0; s < total; s++) {
            if (extraStreams & (1u << s)) {
                w98_write8(ext->MmioBase, 0x80u + s * 0x20u + HDA_SD_STS, HDA_SD_STS_INT_MASK);
            }
        }
    }

    if (intsts & HDA_INTSTS_CIS) {
        uint8_t rsts = w98_read8(ext->MmioBase, HDA_REG_RIRBSTS);
        uint8_t csts = w98_read8(ext->MmioBase, HDA_REG_CORBSTS);
        USHORT ssts  = w98_read16(ext->MmioBase, HDA_REG_STATESTS);
        if (rsts & HDA_RIRBSTS_MASK) {
            w98_write8(ext->MmioBase, HDA_REG_RIRBSTS, HDA_RIRBSTS_MASK);
            if (ext->Core.rirb_irq_en) {
                KeInsertQueueDpc(&ext->UnsolDpc, NULL, NULL);
            }
        }
        if (csts & 0x01u) {
            w98_write8(ext->MmioBase, HDA_REG_CORBSTS, 0x01u);
        }
        if (ssts & 0x7FFFu) {
            w98_write16(ext->MmioBase, HDA_REG_WAKEEN, 0u);
            w98_write16(ext->MmioBase, HDA_REG_STATESTS, (USHORT)(ssts & 0x7FFFu));
        }
    }

    (void)w98_read32(ext->MmioBase, HDA_REG_INTSTS);

    if (queueStream) {
        KeInsertQueueDpc(&ext->StreamDpc, NULL, NULL);
    }
    return TRUE;
}

/* =========================================================================
 * Stream Lifecycle Helpers (PASSIVE_LEVEL)
 * ========================================================================= */
static VOID HdaNt4StateLock(PHDANT4_EXT ext) {
    KeWaitForSingleObject(&ext->StateMutex, Executive, KernelMode, FALSE, NULL);
}

static VOID HdaNt4StateUnlock(PHDANT4_EXT ext) {
    KeReleaseMutex(&ext->StateMutex, FALSE);
}

/*
 * StateMutex held. Start or stop the shared DMA stream so that it runs exactly
 * while at least one client is started and not paused. `purge` discards queued
 * audio when nothing is left to play (reset / close).
 */
static NTSTATUS HdaNt4SyncDma(PHDANT4_EXT ext, BOOLEAN purge) {
    KIRQL irql;
    BOOLEAN want, running;

    KeAcquireSpinLock(&ext->RingLock, &irql);
    want = HdaNt4AnyActiveLocked(ext);
    running = ext->DmaRunning;
    KeReleaseSpinLock(&ext->RingLock, irql);

    if (want && !running) {
        if (ext->DmaNeedsSetup) {
            int rc;
            KeAcquireSpinLock(&ext->RingLock, &irql);
            hdant4_ring_init(&ext->OutRing, ext->OutDmaVa, HDANT4_DMA_BUF_SIZE, 16u, 2u);
            KeReleaseSpinLock(&ext->RingLock, irql);

            KeAcquireSpinLock(&ext->VerbLock, &irql);
            if ((*(volatile LONG *)&ext->GpuIgfxInitState) == 2) {
                HdaNt4IgfxSetAudioRate(ext, ext->HwRate);
            }
            rc = hda_stream_setup(&ext->Core, &ext->Core.out_stream,
                                  ext->OutDmaPhys, HDANT4_DMA_BUF_SIZE,
                                  HDANT4_BDL_FRAGS, ext->HwHdaFmt);
            KeReleaseSpinLock(&ext->VerbLock, irql);
            if (rc != 0)
                return STATUS_IO_DEVICE_ERROR;
            ext->DmaNeedsSetup = FALSE;
        }
        KeAcquireSpinLock(&ext->RingLock, &irql);
        HdaNt4MixLocked(ext, FALSE);              /* prefill before the hardware starts */
        ext->DmaRunning = TRUE;
        KeReleaseSpinLock(&ext->RingLock, irql);
        HdaNt4SyncStreamStart(ext, &ext->Core.out_stream);
        HdaNt4ArmBackupTimer(ext);
    } else if (!want && running) {
        HdaNt4SyncStreamStop(ext, &ext->Core.out_stream);
        KeAcquireSpinLock(&ext->RingLock, &irql);
        hdant4_ring_out_advance(&ext->OutRing, ext->OutDmaVa,
                                hda_stream_get_lpib(&ext->Core, &ext->Core.out_stream));
        ext->DmaRunning = FALSE;
        KeReleaseSpinLock(&ext->RingLock, irql);
    }
    if (!want && purge) {
        ext->DmaNeedsSetup = TRUE;                /* ring and stream restart clean next time */
    }
    return STATUS_SUCCESS;
}

/* StateMutex held. */
static VOID HdaNt4CloseOutClient(PHDANT4_EXT ext, PFILE_OBJECT owner) {
    HDANT4_OUT_CLIENT *c = HdaNt4FindClient(ext, owner);
    KIRQL irql;
    PUCHAR fifo;
    ULONG underruns, starved, byTick, byWrite;

    if (!c) return;
    KeAcquireSpinLock(&ext->RingLock, &irql);
    fifo = c->FifoBuf;
    underruns = ext->OutRing.underruns;
    starved   = ext->Starved;
    byTick    = ext->MixByTick;
    byWrite   = ext->MixByWrite;
    c->Owner = NULL;
    c->Started = FALSE;
    c->Paused = FALSE;
    c->FifoBuf = NULL;
    KeReleaseSpinLock(&ext->RingLock, irql);

    if (HdaNt4CountClients(ext) == 0u) {
        ext->HwRate = 0u;
    }
    HdaNt4SyncDma(ext, TRUE);
    W98Free(fifo);
    if (underruns != 0u) {
        HdaNt4WriteDiagDword(L"DiagUnderruns", underruns);
    }
    HdaNt4WriteDiagDword(L"DiagMixStarved", starved);
    HdaNt4WriteDiagDword(L"DiagMixByTick", byTick);
    HdaNt4WriteDiagDword(L"DiagMixByWrite", byWrite);
}

static VOID HdaNt4CloseInStream(PHDANT4_EXT ext) {
    KIRQL oldIrql;
    if (!ext) return;

    HdaNt4SyncStreamStop(ext, &ext->Core.in_stream);
    KeAcquireSpinLock(&ext->RingLock, &oldIrql);
    ext->InRunning = FALSE;
    ext->InOpen    = FALSE;
    ext->InOwner   = NULL;
    if (ext->InDmaVa) {
        hdant4_ring_init(&ext->InRing, ext->InDmaVa, HDANT4_DMA_BUF_SIZE, 16u, 2u);
    }
    KeReleaseSpinLock(&ext->RingLock, oldIrql);
}

/* StateMutex held. The first client picks the hardware rate; later ones follow it. */
static NTSTATUS HdaNt4OpenOutClient(
    PHDANT4_EXT ext, PFILE_OBJECT owner, const hdant4_stream_fmt_t *fmt, ULONG *hwRate)
{
    ULONG i, slot = HDANT4_MIX_MAX_CLIENTS;
    PUCHAR fifo;
    KIRQL irql;

    if (!ext->OutDmaVa)
        return STATUS_INVALID_DEVICE_STATE;
    if (HdaNt4FindClient(ext, owner))
        return STATUS_DEVICE_BUSY;
    if (fmt->channels != 2u || fmt->bits_per_sample != 16u)
        return STATUS_INVALID_PARAMETER;
    for (i = 0; i < HDANT4_MIX_MAX_CLIENTS; i++) {
        if (!ext->Out[i].Owner) { slot = i; break; }
    }
    if (slot == HDANT4_MIX_MAX_CLIENTS)
        return STATUS_DEVICE_BUSY;

    if (HdaNt4CountClients(ext) == 0u) {
        ULONG rate = (fmt->sample_rate == 44100u || fmt->sample_rate == 96000u)
                     ? fmt->sample_rate : 48000u;
        uint16_t hf = hda_encode_format(rate, 16u, 2u);
        if (hf == 0u)
            return STATUS_INVALID_PARAMETER;
        if (ext->HdmiEnabled && (*(volatile LONG *)&ext->GpuIgfxInitState) == 0) {
            HdaNt4EnsureIgfxReady(ext);
        }
        ext->HwRate        = rate;
        ext->HwHdaFmt      = hf;
        ext->DmaNeedsSetup = TRUE;
        HdaNt4WriteDiagDword(L"DiagOutRate", rate);
    }

    fifo = (PUCHAR)W98AllocNonPaged(HDANT4_CLIENT_FIFO_SIZE);
    if (!fifo)
        return STATUS_INSUFFICIENT_RESOURCES;

    KeAcquireSpinLock(&ext->RingLock, &irql);
    RtlZeroMemory(&ext->Out[slot], sizeof(ext->Out[slot]));
    ext->Out[slot].FifoBuf = fifo;
    hdant4_fifo_init(&ext->Out[slot].Fifo, HDANT4_CLIENT_FIFO_SIZE);
    ext->Out[slot].Owner = owner;
    KeReleaseSpinLock(&ext->RingLock, irql);

    *hwRate = ext->HwRate;
    return STATUS_SUCCESS;
}

static NTSTATUS HdaNt4OpenInStream(
    PHDANT4_EXT ext, PFILE_OBJECT Owner, const hdant4_stream_fmt_t *fmt)
{
    uint16_t hdaFmt;
    KIRQL oldIrql;
    int rc;

    if (!ext || !fmt || !ext->InDmaVa || !ext->Core.in_path.valid)
        return STATUS_DEVICE_NOT_READY;
    if (ext->InOpen && ext->InOwner != Owner)
        return STATUS_DEVICE_BUSY;

    hdaFmt = hda_encode_format(fmt->sample_rate, fmt->bits_per_sample, fmt->channels);
    if (hdaFmt == 0u)
        return STATUS_INVALID_PARAMETER;

    HdaNt4SyncStreamStop(ext, &ext->Core.in_stream);

    KeAcquireSpinLock(&ext->RingLock, &oldIrql);
    hdant4_ring_init(&ext->InRing, ext->InDmaVa, HDANT4_DMA_BUF_SIZE,
                     fmt->bits_per_sample, fmt->channels);
    ext->InRunning    = FALSE;
    ext->InSampleRate = fmt->sample_rate;
    ext->InHdaFmt     = hdaFmt;
    KeReleaseSpinLock(&ext->RingLock, oldIrql);

    KeAcquireSpinLock(&ext->VerbLock, &oldIrql);
    rc = hda_stream_setup(&ext->Core, &ext->Core.in_stream,
                          ext->InDmaPhys, HDANT4_DMA_BUF_SIZE,
                          HDANT4_BDL_FRAGS, hdaFmt);
    KeReleaseSpinLock(&ext->VerbLock, oldIrql);

    if (rc != 0)
        return STATUS_IO_DEVICE_ERROR;

    KeAcquireSpinLock(&ext->RingLock, &oldIrql);
    ext->InOpen  = TRUE;
    ext->InOwner = Owner;
    KeReleaseSpinLock(&ext->RingLock, oldIrql);
    return STATUS_SUCCESS;
}

/* =========================================================================
 * IRP Dispatch Routines
 * ========================================================================= */
static NTSTATUS NTAPI HdaNt4CreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    UNREFERENCED_PARAMETER(DeviceObject);
    return W98CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS NTAPI HdaNt4Cleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PHDANT4_EXT ext = (PHDANT4_EXT)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    if (ext && sp && sp->FileObject) {
        HdaNt4StateLock(ext);
        HdaNt4CloseOutClient(ext, sp->FileObject);
        if (ext->InOpen && ext->InOwner == sp->FileObject) {
            HdaNt4CloseInStream(ext);
        }
        HdaNt4StateUnlock(ext);
    }
    return W98CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

static VOID HdaNt4ShutdownHardware(PHDANT4_EXT ext) {
    if (!ext) return;
    if (InterlockedExchange(&ext->Stopping, 1) != 0)
        return;

    KeCancelTimer(&ext->BackupTimer);
    KeRemoveQueueDpc(&ext->StreamDpc);
    KeRemoveQueueDpc(&ext->TimerDpc);
    KeRemoveQueueDpc(&ext->UnsolDpc);

    if (ext->MmioBase) {
        HdaNt4SyncStreamStop(ext, &ext->Core.out_stream);
        HdaNt4SyncStreamStop(ext, &ext->Core.in_stream);
        w98_write32(ext->MmioBase, HDA_REG_INTCTL, 0u);
    }

    if (ext->IrqConnected && ext->Interrupt) {
        IoDisconnectInterrupt(ext->Interrupt);
        ext->Interrupt = NULL;
        ext->IrqConnected = FALSE;
    }

    while (ext->ActiveDpcs != 0) {
        KeStallExecutionProcessor(50u);
    }

    hda_shutdown(&ext->Core);
}

static NTSTATUS NTAPI HdaNt4ShutdownIrp(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PHDANT4_EXT ext = (PHDANT4_EXT)DeviceObject->DeviceExtension;
    HdaNt4ShutdownHardware(ext);
    return W98CompleteIrp(Irp, STATUS_SUCCESS, 0);
}

static NTSTATUS NTAPI HdaNt4DeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    PHDANT4_EXT ext = (PHDANT4_EXT)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code   = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen  = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf    = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;
    KIRQL oldIrql;

    if (!ext || ext->Stopping || !ext->MmioBase) {
        return W98CompleteIrp(Irp, STATUS_DEVICE_NOT_READY, 0);
    }

    switch (code) {
    case IOCTL_HDANT4_GET_CAPS: {
        hdant4_caps_t *caps = (hdant4_caps_t *)buf;
        if (outLen < sizeof(*caps) || !caps) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(caps, sizeof(*caps));
        caps->version = HDANT4_ABI_VERSION;
        caps->flags = 0u;
        if (ext->Core.num_out_paths > 0 || ext->HdmiEnabled) {
            caps->flags |= HDANT4_CAP_PLAYBACK;
        }
        if (ext->Core.in_path.valid) {
            caps->flags |= HDANT4_CAP_CAPTURE;
        }
        if (ext->Core.codec_found) {
            caps->flags |= HDANT4_CAP_ANALOG;
            caps->codec_vid = ext->Core.vendor_id;
        }
        if (ext->Core.hdmi.found || ext->HdmiEnabled) {
            caps->flags |= HDANT4_CAP_HDMI;
            caps->hdmi_vid = ext->Core.hdmi.vendor_id;
        }
        caps->dma_buf_size = HDANT4_DMA_BUF_SIZE;
        info = sizeof(*caps);
        break;
    }

    case IOCTL_HDANT4_DIAG: {
        static const PCWSTR diagNames[8] = {
            L"DiagMidiMsgs", L"DiagMidiMaxBurst", L"DiagMidiResyncs", L"DiagMidiFifoFull",
            L"DiagMidiLowQueue", L"DiagMidiSteals", L"DiagMidiPeakVoices", L"DiagMidiDropped"
        };
        ULONG di;
        if (inLen < sizeof(hdant4_diag_t) || !buf) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        for (di = 0; di < 8u; di++) {
            HdaNt4WriteDiagDword(diagNames[di], ((const hdant4_diag_t *)buf)->v[di]);
        }
        break;
    }

    case IOCTL_HDANT4_OUT_OPEN: {
        ULONG hwRate = 0u;
        if (inLen < sizeof(hdant4_stream_fmt_t) || !buf) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        HdaNt4StateLock(ext);
        status = HdaNt4OpenOutClient(ext, sp->FileObject, (const hdant4_stream_fmt_t *)buf, &hwRate);
        HdaNt4StateUnlock(ext);
        if (NT_SUCCESS(status) && outLen >= sizeof(hdant4_open_reply_t)) {
            ((hdant4_open_reply_t *)buf)->hw_rate = hwRate;
            info = sizeof(hdant4_open_reply_t);
        }
        break;
    }

    case IOCTL_HDANT4_OUT_CLOSE: {
        HdaNt4StateLock(ext);
        HdaNt4CloseOutClient(ext, sp->FileObject);
        HdaNt4StateUnlock(ext);
        break;
    }

    case IOCTL_HDANT4_OUT_START:
    case IOCTL_HDANT4_OUT_STOP:
    case IOCTL_HDANT4_OUT_PAUSE: {
        HDANT4_OUT_CLIENT *c = HdaNt4FindClient(ext, sp->FileObject);
        if (!c) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        HdaNt4StateLock(ext);
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        if (code == IOCTL_HDANT4_OUT_START) {
            c->Started = TRUE;
            c->Paused  = FALSE;
        } else if (code == IOCTL_HDANT4_OUT_PAUSE) {
            c->Paused = TRUE;
        } else {
            c->Started = FALSE;
            c->Paused  = FALSE;
        }
        KeReleaseSpinLock(&ext->RingLock, oldIrql);
        status = HdaNt4SyncDma(ext, FALSE);
        HdaNt4StateUnlock(ext);
        break;
    }

    case IOCTL_HDANT4_OUT_RESET: {
        HDANT4_OUT_CLIENT *c = HdaNt4FindClient(ext, sp->FileObject);
        if (!c) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        HdaNt4StateLock(ext);
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        hdant4_fifo_init(&c->Fifo, HDANT4_CLIENT_FIFO_SIZE);
        c->Pulled  = 0u;
        c->Written = 0u;
        c->Started = FALSE;
        c->Paused  = FALSE;
        KeReleaseSpinLock(&ext->RingLock, oldIrql);
        status = HdaNt4SyncDma(ext, TRUE);
        HdaNt4StateUnlock(ext);
        break;
    }

    case IOCTL_HDANT4_OUT_WRITE: {
        HDANT4_OUT_CLIENT *c = HdaNt4FindClient(ext, sp->FileObject);
        hdant4_write_reply_t reply;
        uint32_t written;
        uint64_t played;

        if (!c || !c->FifoBuf) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        if (outLen < sizeof(reply) || !buf) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (inLen > HDANT4_MAX_IO_CHUNK) {
            inLen = HDANT4_MAX_IO_CHUNK;
        }

        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        if (ext->DmaRunning) {
            hdant4_ring_out_advance(&ext->OutRing, ext->OutDmaVa,
                                    hda_stream_get_lpib(&ext->Core, &ext->Core.out_stream));
        }
        written = hdant4_fifo_write(&c->Fifo, c->FifoBuf, (const uint8_t *)buf, inLen);
        c->Written += written;
        if (written != 0u && ext->DmaRunning) {
            HdaNt4MixLocked(ext, FALSE);          /* low latency: do not wait for the next tick */
        }
        played = HdaNt4ClientPlayedLocked(ext, c);
        reply.written        = written;
        reply.free_bytes     = hdant4_fifo_free(&c->Fifo);
        reply.buffered_bytes = c->Fifo.count;
        reply.played_lo      = (uint32_t)(played & 0xFFFFFFFFu);
        reply.played_hi      = (uint32_t)(played >> 32);
        KeReleaseSpinLock(&ext->RingLock, oldIrql);

        RtlCopyMemory(buf, &reply, sizeof(reply));
        info = sizeof(reply);
        break;
    }

    case IOCTL_HDANT4_OUT_GET_STATUS: {
        HDANT4_OUT_CLIENT *c = HdaNt4FindClient(ext, sp->FileObject);
        hdant4_status_t *st = (hdant4_status_t *)buf;
        uint64_t played;

        if (!c) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        if (outLen < sizeof(*st) || !st) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(st, sizeof(*st));
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        if (ext->DmaRunning) {
            hdant4_ring_out_advance(&ext->OutRing, ext->OutDmaVa,
                                    hda_stream_get_lpib(&ext->Core, &ext->Core.out_stream));
        }
        played = HdaNt4ClientPlayedLocked(ext, c);
        st->running        = (c->Started && !c->Paused && ext->DmaRunning) ? 1u : 0u;
        st->paused         = c->Paused ? 1u : 0u;
        st->lpib           = ext->OutRing.last_lpib;
        st->buffered_bytes = c->Fifo.count;
        st->free_bytes     = hdant4_fifo_free(&c->Fifo);
        st->played_lo      = (uint32_t)(played & 0xFFFFFFFFu);
        st->played_hi      = (uint32_t)(played >> 32);
        st->written_lo     = (uint32_t)(c->Written & 0xFFFFFFFFu);
        st->written_hi     = (uint32_t)(c->Written >> 32);
        st->underruns      = ext->OutRing.underruns;
        KeReleaseSpinLock(&ext->RingLock, oldIrql);
        info = sizeof(*st);
        break;
    }

    case IOCTL_HDANT4_IN_OPEN: {
        if (inLen < sizeof(hdant4_stream_fmt_t) || !buf) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = HdaNt4OpenInStream(ext, sp->FileObject, (const hdant4_stream_fmt_t *)buf);
        break;
    }

    case IOCTL_HDANT4_IN_CLOSE: {
        HdaNt4CloseInStream(ext);
        break;
    }

    case IOCTL_HDANT4_IN_START: {
        if (!ext->InOpen) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        if (!ext->InRunning) {
            ext->InRunning = TRUE;
            KeReleaseSpinLock(&ext->RingLock, oldIrql);
            HdaNt4SyncStreamStart(ext, &ext->Core.in_stream);
            HdaNt4ArmBackupTimer(ext);
        } else {
            KeReleaseSpinLock(&ext->RingLock, oldIrql);
        }
        break;
    }

    case IOCTL_HDANT4_IN_STOP: {
        if (!ext->InOpen) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        HdaNt4SyncStreamStop(ext, &ext->Core.in_stream);
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        if (ext->InRunning && ext->InDmaVa) {
            uint32_t lpib = hda_stream_get_lpib(&ext->Core, &ext->Core.in_stream);
            hdant4_ring_in_advance(&ext->InRing, lpib);
        }
        ext->InRunning = FALSE;
        KeReleaseSpinLock(&ext->RingLock, oldIrql);
        break;
    }

    case IOCTL_HDANT4_IN_RESET: {
        int rc;
        if (!ext->InOpen) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        HdaNt4SyncStreamStop(ext, &ext->Core.in_stream);
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        ext->InRunning = FALSE;
        hdant4_ring_init(&ext->InRing, ext->InDmaVa, HDANT4_DMA_BUF_SIZE,
                         ext->InRing.bits, ext->InRing.channels);
        KeReleaseSpinLock(&ext->RingLock, oldIrql);

        KeAcquireSpinLock(&ext->VerbLock, &oldIrql);
        rc = hda_stream_setup(&ext->Core, &ext->Core.in_stream,
                              ext->InDmaPhys, HDANT4_DMA_BUF_SIZE,
                              HDANT4_BDL_FRAGS, ext->InHdaFmt);
        KeReleaseSpinLock(&ext->VerbLock, oldIrql);
        if (rc != 0) status = STATUS_IO_DEVICE_ERROR;
        break;
    }

    case IOCTL_HDANT4_IN_READ: {
        uint32_t got;
        if (!ext->InOpen || !ext->InDmaVa) {
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        if (outLen == 0u || !buf) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        if (outLen > HDANT4_MAX_IO_CHUNK) {
            outLen = HDANT4_MAX_IO_CHUNK;
        }
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        if (ext->InRunning) {
            uint32_t lpib = hda_stream_get_lpib(&ext->Core, &ext->Core.in_stream);
            hdant4_ring_in_advance(&ext->InRing, lpib);
        }
        got = hdant4_ring_in_read(&ext->InRing, ext->InDmaVa, (uint8_t *)buf, outLen);
        KeReleaseSpinLock(&ext->RingLock, oldIrql);
        info = got;
        break;
    }

    case IOCTL_HDANT4_IN_GET_STATUS: {
        hdant4_status_t *st = (hdant4_status_t *)buf;
        if (outLen < sizeof(*st) || !st) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(st, sizeof(*st));
        KeAcquireSpinLock(&ext->RingLock, &oldIrql);
        if (ext->InRunning && ext->InDmaVa) {
            uint32_t lpib = hda_stream_get_lpib(&ext->Core, &ext->Core.in_stream);
            hdant4_ring_in_advance(&ext->InRing, lpib);
        }
        st->running        = ext->InRunning ? 1u : 0u;
        st->lpib           = ext->InRing.last_lpib;
        st->buffered_bytes = ext->InRing.buffered;
        st->played_lo      = (uint32_t)(ext->InRing.total_hw_bytes & 0xFFFFFFFFu);
        st->played_hi      = (uint32_t)(ext->InRing.total_hw_bytes >> 32);
        st->written_lo     = (uint32_t)(ext->InRing.total_sw_bytes & 0xFFFFFFFFu);
        st->written_hi     = (uint32_t)(ext->InRing.total_sw_bytes >> 32);
        st->underruns      = ext->InRing.underruns;
        KeReleaseSpinLock(&ext->RingLock, oldIrql);
        info = sizeof(*st);
        break;
    }

    case IOCTL_HDANT4_GET_MIXER: {
        hdant4_mixer_t *mx = (hdant4_mixer_t *)buf;
        int32_t olo = 0, ohi = 0, ilo = 0, ihi = 0;
        uint32_t ostep = 0, istep = 0;
        if (outLen < sizeof(*mx) || !mx) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        RtlZeroMemory(mx, sizeof(*mx));
        KeAcquireSpinLock(&ext->VerbLock, &oldIrql);
        hda_get_output_vol_range(&ext->Core, &olo, &ohi, &ostep);
        hda_get_input_vol_range(&ext->Core, &ilo, &ihi, &istep);
        mx->out_vol_l = hdant4_ks_db_to_vol16(hda_get_output_volume(&ext->Core, 0), olo, ohi);
        mx->out_vol_r = hdant4_ks_db_to_vol16(hda_get_output_volume(&ext->Core, 1), olo, ohi);
        mx->out_mute  = hda_get_output_mute(&ext->Core);
        mx->in_vol_l  = hdant4_ks_db_to_vol16(hda_get_input_volume(&ext->Core, 0), ilo, ihi);
        mx->in_vol_r  = hdant4_ks_db_to_vol16(hda_get_input_volume(&ext->Core, 1), ilo, ihi);
        mx->in_mute   = hda_get_input_mute(&ext->Core);
        KeReleaseSpinLock(&ext->VerbLock, oldIrql);
        info = sizeof(*mx);
        break;
    }

    case IOCTL_HDANT4_SET_MIXER: {
        const hdant4_mixer_t *mx = (const hdant4_mixer_t *)buf;
        int32_t olo = 0, ohi = 0, ilo = 0, ihi = 0;
        uint32_t ostep = 0, istep = 0;
        if (inLen < sizeof(*mx) || !mx) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        KeAcquireSpinLock(&ext->VerbLock, &oldIrql);
        if (mx->mask & HDANT4_MIXER_SET_OUT_VOL) {
            hda_get_output_vol_range(&ext->Core, &olo, &ohi, &ostep);
            hda_set_output_volume(&ext->Core, 0, hdant4_vol16_to_ks_db(mx->out_vol_l, olo, ohi));
            hda_set_output_volume(&ext->Core, 1, hdant4_vol16_to_ks_db(mx->out_vol_r, olo, ohi));
            HdaNt4RefreshSoftGain(ext);
        }
        if (mx->mask & HDANT4_MIXER_SET_OUT_MUTE) {
            hda_set_output_mute(&ext->Core, mx->out_mute ? 1u : 0u);
            HdaNt4RefreshSoftGain(ext);
        }
        if (mx->mask & HDANT4_MIXER_SET_IN_VOL) {
            hda_get_input_vol_range(&ext->Core, &ilo, &ihi, &istep);
            hda_set_input_volume(&ext->Core, 0, hdant4_vol16_to_ks_db(mx->in_vol_l, ilo, ihi));
            hda_set_input_volume(&ext->Core, 1, hdant4_vol16_to_ks_db(mx->in_vol_r, ilo, ihi));
        }
        if (mx->mask & HDANT4_MIXER_SET_IN_MUTE) {
            hda_set_input_mute(&ext->Core, mx->in_mute ? 1u : 0u);
        }
        KeReleaseSpinLock(&ext->VerbLock, oldIrql);
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    return W98CompleteIrp(Irp, status, info);
}

/* =========================================================================
 * DriverUnload & DriverEntry
 * ========================================================================= */
static VOID NTAPI HdaNt4Unload(PDRIVER_OBJECT DriverObject) {
    UNICODE_STRING dosName;
    PDEVICE_OBJECT devObj = g_HdaNt4DevObj ? g_HdaNt4DevObj : DriverObject->DeviceObject;

    if (devObj) {
        PHDANT4_EXT ext = (PHDANT4_EXT)devObj->DeviceExtension;
        IoUnregisterShutdownNotification(devObj);
        RtlInitUnicodeString(&dosName, HDANT4_DOS_DEVICE_NAME);
        IoDeleteSymbolicLink(&dosName);

        if (ext) {
            HdaNt4ShutdownHardware(ext);
            {
                ULONG ci;
                for (ci = 0; ci < HDANT4_MIX_MAX_CLIENTS; ci++) {
                    W98Free(ext->Out[ci].FifoBuf);
                    ext->Out[ci].FifoBuf = NULL;
                    ext->Out[ci].Owner = NULL;
                }
            }
            if (ext->OutDmaVa) {
                osal_dma_free(ext->OutDmaVa, HDANT4_DMA_BUF_SIZE);
                ext->OutDmaVa = NULL;
            }
            if (ext->InDmaVa) {
                osal_dma_free(ext->InDmaVa, HDANT4_DMA_BUF_SIZE);
                ext->InDmaVa = NULL;
            }
            if (ext->MmioBase) {
                MmUnmapIoSpace(ext->MmioBase, ext->MmioLength);
                ext->MmioBase = NULL;
            }
            if (ext->GpuMmioBase) {
                MmUnmapIoSpace(ext->GpuMmioBase, ext->GpuMmioLength);
                ext->GpuMmioBase = NULL;
            }
        }
        IoDeleteDevice(devObj);
        g_HdaNt4DevObj = NULL;
    }
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    UNICODE_STRING devName, dosName;
    PDEVICE_OBJECT devObj = NULL;
    PHDANT4_EXT ext;
    ULONG pciBus = 0, pciSlot = 0, bar0 = 0;
    USHORT vid = 0, did = 0;
    UCHAR irqLine = 0;
    PHYSICAL_ADDRESS rawBar, transBar;
    ULONG addrSpace = 0;
    NTSTATUS status;
    int attempt;
    BOOLEAN probed = FALSE;

    UNREFERENCED_PARAMETER(RegistryPath);

    if (!HdaNt4FindPciHda(&pciBus, &pciSlot, &vid, &did, &bar0, &irqLine)) {
        return STATUS_NO_SUCH_DEVICE;
    }

    RtlInitUnicodeString(&devName, HDANT4_NT_DEVICE_NAME);
    status = IoCreateDevice(DriverObject, sizeof(HDANT4_EXT), &devName,
                            FILE_DEVICE_SOUND, 0, FALSE, &devObj);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    ext = (PHDANT4_EXT)devObj->DeviceExtension;
    RtlZeroMemory(ext, sizeof(*ext));
    ext->DeviceObject  = devObj;
    ext->PciBus        = pciBus;
    ext->PciSlot       = pciSlot;
    ext->VendorId      = vid;
    ext->DeviceId      = did;
    ext->HdmiEnabled   = HdaNt4ReadParamFlag(L"DisableHdmiAudio") ? FALSE : TRUE;
    ext->ForceIgfxMmio = HdaNt4ReadParamFlag(L"ForceIgfxMmio");
    ext->MmioLength    = HDA_MMIO_MAP_SIZE;

    KeInitializeSpinLock(&ext->VerbLock);
    KeInitializeSpinLock(&ext->RingLock);
    KeInitializeMutex(&ext->StateMutex, 0u);
    KeInitializeDpc(&ext->StreamDpc, HdaNt4StreamDpc, ext);
    KeInitializeDpc(&ext->TimerDpc,  HdaNt4TimerDpc,  ext);
    KeInitializeDpc(&ext->UnsolDpc,  HdaNt4UnsolDpc,  ext);
    KeInitializeTimer(&ext->BackupTimer);

    /* Configure PCI Bus Master / Memory Space / Legacy INTx and Intel PCH TCSEL/DEVC */
    HdaNt4PciEnableAndDisableMsi(pciBus, pciSlot);
    if (vid == 0x8086u) {
        UCHAR tcsel = HdaNt4PciRead8(pciBus, pciSlot, HDA_PCI_TCSEL);
        USHORT devc = HdaNt4PciRead16(pciBus, pciSlot, HDA_PCI_DEVC);
        HdaNt4PciWrite8(pciBus, pciSlot, HDA_PCI_TCSEL, (UCHAR)(tcsel & ~HDA_PCI_TCSEL_MASK));
        if (devc & HDA_PCI_DEVC_NOSNOOP) {
            HdaNt4PciWrite16(pciBus, pciSlot, HDA_PCI_DEVC, (USHORT)(devc & ~HDA_PCI_DEVC_NOSNOOP));
        }
    }

    rawBar.QuadPart = (LONGLONG)bar0;
    transBar = rawBar;
    HalTranslateBusAddress(PCIBus, pciBus, rawBar, &addrSpace, &transBar);
    ext->MmioBase = MmMapIoSpace(transBar, ext->MmioLength, MmNonCached);
    if (!ext->MmioBase) {
        IoDeleteDevice(devObj);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Pre-allocate contiguous 32-bit DMA buffers at boot while physical memory is unfragmented */
    ext->OutDmaVa = (PUCHAR)osal_dma_alloc(HDANT4_DMA_BUF_SIZE, 128u, &ext->OutDmaPhys);
    ext->InDmaVa  = (PUCHAR)osal_dma_alloc(HDANT4_DMA_BUF_SIZE, 128u, &ext->InDmaPhys);
    if (!ext->OutDmaVa || !ext->InDmaVa) {
        if (ext->OutDmaVa) osal_dma_free(ext->OutDmaVa, HDANT4_DMA_BUF_SIZE);
        if (ext->InDmaVa)  osal_dma_free(ext->InDmaVa, HDANT4_DMA_BUF_SIZE);
        MmUnmapIoSpace(ext->MmioBase, ext->MmioLength);
        IoDeleteDevice(devObj);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Initialize HDA controller & probe analog/HDMI codecs (GPU 00:02.0 untouched at boot) */
    ext->Core.disable_hdmi = ext->HdmiEnabled ? 0u : 1u;
    for (attempt = 0; attempt < 2; attempt++) {
        int initRc;
        if (attempt > 0) {
            hda_shutdown(&ext->Core);
        }
        HdaNt4SetMiscbdcge(ext, FALSE);
        initRc = hda_init(&ext->Core, ext->MmioBase, 0u);
        HdaNt4SetMiscbdcge(ext, TRUE);
        if (initRc == 0) {
            ext->Core.disable_hdmi = ext->HdmiEnabled ? 0u : 1u;
            if (hda_probe_codecs(&ext->Core) == 0) {
                probed = TRUE;
                break;
            }
        }
    }

    if (!probed ||
        ((!ext->Core.codec_found || (ext->Core.num_out_paths == 0 && !ext->Core.in_path.valid)) &&
         (!ext->Core.hdmi.found || ext->Core.hdmi.num_paths == 0))) {
        hda_shutdown(&ext->Core);
        osal_dma_free(ext->OutDmaVa, HDANT4_DMA_BUF_SIZE);
        osal_dma_free(ext->InDmaVa, HDANT4_DMA_BUF_SIZE);
        MmUnmapIoSpace(ext->MmioBase, ext->MmioLength);
        IoDeleteDevice(devObj);
        return STATUS_IO_DEVICE_ERROR;
    }

    if (hda_stream_alloc_bdl(&ext->Core.out_stream) != 0 ||
        hda_stream_alloc_bdl(&ext->Core.in_stream) != 0) {
        hda_shutdown(&ext->Core);
        osal_dma_free(ext->OutDmaVa, HDANT4_DMA_BUF_SIZE);
        osal_dma_free(ext->InDmaVa, HDANT4_DMA_BUF_SIZE);
        MmUnmapIoSpace(ext->MmioBase, ext->MmioLength);
        IoDeleteDevice(devObj);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Enable Q15 software master volume whenever HDMI is enabled (HDMI has no amp) */
    if (ext->HdmiEnabled) {
        hda_set_soft_vol_mode(&ext->Core, 1u);
        ext->SoftVolActive = TRUE;
    }
    hda_set_output_volume(&ext->Core, -1, -12 * 65536);
    HdaNt4RefreshSoftGain(ext);

    /* Connect shared level-triggered PCI INTx if BIOS assigned an IRQ line */
    if (irqLine != 0u && irqLine != 0xFFu) {
        KIRQL irql = 0;
        KAFFINITY affinity = 0;
        ULONG vector = HalGetInterruptVector(PCIBus, pciBus, irqLine, irqLine, &irql, &affinity);
        if (vector != 0u && affinity != 0u) {
            NTSTATUS irqSt = IoConnectInterrupt(
                &ext->Interrupt, HdaNt4Isr, ext, NULL,
                vector, irql, irql, LevelSensitive, TRUE, affinity, FALSE);
            if (NT_SUCCESS(irqSt)) {
                ext->IrqConnected = TRUE;
                /* Clear sticky controller status bits and enable stream interrupts (GIE only; no CIE) */
                w98_write16(ext->MmioBase, HDA_REG_WAKEEN, 0u);
                w98_write16(ext->MmioBase, HDA_REG_STATESTS, 0x7FFFu);
                w98_write8(ext->MmioBase, HDA_REG_CORBSTS, 0x01u);
                w98_write8(ext->MmioBase, HDA_REG_RIRBSTS, HDA_RIRBSTS_MASK);
                (void)w98_read32(ext->MmioBase, HDA_REG_INTSTS);
                w98_write32(ext->MmioBase, HDA_REG_INTCTL, HDA_INTCTL_GIE);
            }
        }
    }

    /* Create \DosDevices\HdaNt4 symlink */
    RtlInitUnicodeString(&dosName, HDANT4_DOS_DEVICE_NAME);
    status = IoCreateSymbolicLink(&dosName, &devName);
    if (!NT_SUCCESS(status)) {
        HdaNt4ShutdownHardware(ext);
        osal_dma_free(ext->OutDmaVa, HDANT4_DMA_BUF_SIZE);
        osal_dma_free(ext->InDmaVa, HDANT4_DMA_BUF_SIZE);
        MmUnmapIoSpace(ext->MmioBase, ext->MmioLength);
        IoDeleteDevice(devObj);
        return status;
    }

    g_HdaNt4DevObj = devObj;
    devObj->Flags |= DO_BUFFERED_IO;
    devObj->Flags &= ~DO_DEVICE_INITIALIZING;

    DriverObject->MajorFunction[IRP_MJ_CREATE]         = HdaNt4CreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = HdaNt4CreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP]        = HdaNt4Cleanup;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = HdaNt4DeviceControl;
    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN]       = HdaNt4ShutdownIrp;
    DriverObject->DriverUnload                         = HdaNt4Unload;

    IoRegisterShutdownNotification(devObj);

    /* Record lightweight diagnostics under Services\hdant4\Parameters */
    HdaNt4WriteDiagDword(L"DiagPciId", ((ULONG)did << 16) | (ULONG)vid);
    HdaNt4WriteDiagDword(L"DiagCodec", ext->Core.codec_found ? ext->Core.vendor_id : 0u);
    HdaNt4WriteDiagDword(L"DiagHdmi", ext->Core.hdmi.found ? ext->Core.hdmi.vendor_id : 0u);
    HdaNt4WriteDiagDword(L"DiagIrq", ext->IrqConnected ? (ULONG)irqLine : 0xFFFF0000u | (ULONG)irqLine);

    return STATUS_SUCCESS;
}
