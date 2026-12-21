/*
 * x2lirq98.c - Windows 98 / 98SE PCI IRQ Routing Miniport (x2lirq98.pci)
 *              for ReBIOS fixed $PIR tables on Radxa X2L (Intel Gemini Lake)
 *
 * Registered under:
 *   HKLM\System\CurrentControlSet\Services\VxD\PCI\IRQMiniports\31F08086
 *     Path     = "X2LIRQ98.PCI"  (REG_SZ, deployed to %WINDIR%\SYSTEM\)
 *     Instance = 00 00 00 00     (REG_BINARY, 4 bytes)
 *
 * ReBIOS builds a valid Microsoft $PIR table (F0000-FFFFF) where every PCI
 * pin's link value is (isa_irq + 1) and bitmap is (1 << isa_irq), with router
 * 00:00.0 (VEN_8086&DEV_31F0) and virtual ELCR at I/O ports 0x4D0/0x4D1.
 *
 * ABI verified directly against Windows 98 SE PCI.VXD and PCIMP.PCI:
 *   - PE32 i386 Native DLL loaded by PCI.VXD via PELDR_LoadModule
 *   - DriverEntry: __stdcall (2 args), returns 0 (STATUS_SUCCESS)
 *   - All 7 PCIMP_IRQ* exports: __cdecl, returning PCIMP status (0 = success)
 *   - Zero external DLL imports (uses inline x86 inb/outb for ELCR)
 */
#include <stdint.h>

#define PCIMP_SUCCESS               0u
#define PCIMP_FAILURE               1u
#define PCIMP_NOT_INITIALIZED_EXIT  2u
#define PCIMP_ALREADY_INITIALIZED   3u
#define PCIMP_NOT_INITIALIZED       4u
#define PCIMP_INVALID_INSTANCE      5u
#define PCIMP_INVALID_LINK          7u
#define PCIMP_INVALID_PARAM         8u

#define PCIMP_UNINIT_SENTINEL       0xFFFFFFFFu
#define PIR_SIGNATURE               0x52495024u /* "$PIR" */
#define MAX_REBIOS_LINK             16u         /* link = isa_irq + 1 (1..16) */

static uint32_t g_Instance = PCIMP_UNINIT_SENTINEL;
static uint8_t  g_RouterBus = 0xFFu;
static uint8_t  g_RouterDevFunc = 0xFFu;
static uint8_t  g_LinkIrq[MAX_REBIOS_LINK + 1u];

static inline uint8_t io_in8(uint16_t port) {
    uint8_t val;
    __asm__ __volatile__("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

static inline void io_out8(uint16_t port, uint8_t val) {
    __asm__ __volatile__("outb %0, %1" : : "a"(val), "Nd"(port));
}

uint32_t __attribute__((stdcall)) DriverEntry(void *DriverObject, void *RegistryPath) {
    (void)DriverObject;
    (void)RegistryPath;
    return 0u;
}

uint32_t __attribute__((cdecl)) PCIMP_IRQInitialize(
    uint32_t ulInstance,
    uint32_t bBus,
    uint32_t bDevFunc)
{
    uint32_t i;

    if (g_Instance != PCIMP_UNINIT_SENTINEL) {
        return PCIMP_ALREADY_INITIALIZED;
    }
    if (ulInstance != 0u) {
        return PCIMP_INVALID_INSTANCE;
    }

    g_Instance = ulInstance;
    g_RouterBus = (uint8_t)(bBus & 0xFFu);
    g_RouterDevFunc = (uint8_t)(bDevFunc & 0xFFu);

    /* ReBIOS $PIR encodes each link as (isa_irq + 1), already routed at boot */
    g_LinkIrq[0] = 0u;
    for (i = 1u; i <= MAX_REBIOS_LINK; i++) {
        g_LinkIrq[i] = (uint8_t)(i - 1u);
    }
    return PCIMP_SUCCESS;
}

uint32_t __attribute__((cdecl)) PCIMP_IRQExit(void) {
    if (g_Instance == PCIMP_UNINIT_SENTINEL) {
        return PCIMP_NOT_INITIALIZED_EXIT;
    }
    g_Instance = PCIMP_UNINIT_SENTINEL;
    g_RouterBus = 0xFFu;
    g_RouterDevFunc = 0xFFu;
    return PCIMP_SUCCESS;
}

uint32_t __attribute__((cdecl)) PCIMP_SetIRQ(uint8_t bIRQNumber, uint8_t bLink) {
    uint8_t fixedIrq;

    if (g_Instance == PCIMP_UNINIT_SENTINEL) {
        return PCIMP_NOT_INITIALIZED;
    }
    if (bLink < 1u || bLink > MAX_REBIOS_LINK) {
        return PCIMP_INVALID_LINK;
    }

    fixedIrq = (uint8_t)(bLink - 1u);
    if (bIRQNumber == 0u) {
        g_LinkIrq[bLink] = 0u;
        return PCIMP_SUCCESS;
    }
    if (bIRQNumber == fixedIrq) {
        g_LinkIrq[bLink] = fixedIrq;
        return PCIMP_SUCCESS;
    }
    return PCIMP_FAILURE;
}

uint32_t __attribute__((cdecl)) PCIMP_GetIRQ(uint8_t *pbIRQNumber, uint8_t bLink) {
    if (g_Instance == PCIMP_UNINIT_SENTINEL) {
        return PCIMP_NOT_INITIALIZED;
    }
    if (!pbIRQNumber) {
        return PCIMP_INVALID_PARAM;
    }
    if (bLink < 1u || bLink > MAX_REBIOS_LINK) {
        return PCIMP_INVALID_LINK;
    }

    *pbIRQNumber = g_LinkIrq[bLink];
    return PCIMP_SUCCESS;
}

uint32_t __attribute__((cdecl)) PCIMP_SetTrigger(uint32_t ulTrigger) {
    if (g_Instance == PCIMP_UNINIT_SENTINEL) {
        return PCIMP_NOT_INITIALIZED;
    }
    if ((ulTrigger & 0xFFFF0000u) != 0u) {
        return PCIMP_INVALID_PARAM;
    }

    io_out8(0x04D0u, (uint8_t)(ulTrigger & 0xFFu));
    io_out8(0x04D1u, (uint8_t)((ulTrigger >> 8) & 0xFFu));
    return PCIMP_SUCCESS;
}

uint32_t __attribute__((cdecl)) PCIMP_GetTrigger(uint32_t *pulTrigger) {
    uint32_t lo, hi;

    if (g_Instance == PCIMP_UNINIT_SENTINEL) {
        return PCIMP_NOT_INITIALIZED;
    }
    if (!pulTrigger) {
        return PCIMP_INVALID_PARAM;
    }

    lo = (uint32_t)io_in8(0x04D0u);
    hi = (uint32_t)io_in8(0x04D1u);
    *pulTrigger = lo | (hi << 8);
    return PCIMP_SUCCESS;
}

uint32_t __attribute__((cdecl)) PCIMP_ValidateTable(void *pTable, uint32_t ulFlags) {
    const uint8_t *buf = (const uint8_t *)pTable;
    uint32_t sig, off;
    uint16_t size;

    (void)ulFlags;

    if (g_Instance == PCIMP_UNINIT_SENTINEL) {
        return PCIMP_NOT_INITIALIZED;
    }
    if (!buf) {
        return PCIMP_INVALID_PARAM;
    }

    sig = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
          ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
    size = (uint16_t)((uint16_t)buf[6] | ((uint16_t)buf[7] << 8));
    if (sig != PIR_SIGNATURE || size < 32u || (size & 0x0Fu) != 0u) {
        return PCIMP_FAILURE;
    }

    /* Validate every non-zero link value is in ReBIOS's 1..16 range */
    for (off = 32u; off + 16u <= (uint32_t)size; off += 16u) {
        uint32_t pin;
        for (pin = 0u; pin < 4u; pin++) {
            uint8_t link = buf[off + 2u + pin * 3u];
            if (link > MAX_REBIOS_LINK) {
                return PCIMP_FAILURE;
            }
        }
    }

    return PCIMP_SUCCESS;
}
