/*
 * ahci_core.h - Portable SATA AHCI 1.0-1.3.1 Host Controller Core
 *
 * Ported from Linux v6.12 drivers/ata/libahci.c & Serial ATA AHCI 1.3.1 Spec.
 * Target environments:
 *   - Bare-metal i386 QEMU test harness (tests/qemu/test_ahci.c, Q35 ICH9 AHCI)
 *   - Windows 98 / 98SE / Win2k / XP / XP x64 ScsiPort miniport (drivers/storage_ahci/ahci98.c)
 *
 * Rules: no OS headers, no locking, no floating point, no 64-bit division.
 */
#ifndef HWCORE_AHCI_CORE_H
#define HWCORE_AHCI_CORE_H

#include "osal.h"
#include <stdint.h>
#include <stddef.h>

/* ---- Global HBA Registers (ABAR / BAR5) --------------------------------- */
#define AHCI_REG_CAP            0x00u
#define AHCI_REG_GHC            0x04u
#define AHCI_REG_IS             0x08u
#define AHCI_REG_PI             0x0Cu
#define AHCI_REG_VS             0x10u
#define AHCI_REG_CAP2           0x24u
#define AHCI_REG_BOHC           0x28u

#define AHCI_GHC_HR             (1u << 0)
#define AHCI_GHC_IE             (1u << 1)
#define AHCI_GHC_AE             (1u << 31)

#define AHCI_CAP_S64A           (1u << 31)
#define AHCI_CAP2_BOH           (1u << 0)
#define AHCI_BOHC_BOS           (1u << 0)
#define AHCI_BOHC_OOS           (1u << 1)
#define AHCI_BOHC_BB            (1u << 4)

/* ---- Per-Port Registers (0x100 + port * 0x80) --------------------------- */
#define AHCI_PORT_BASE(p)       (0x100u + (uint32_t)(p) * 0x80u)
#define AHCI_PxCLB              0x00u
#define AHCI_PxCLBU             0x04u
#define AHCI_PxFB               0x08u
#define AHCI_PxFBU              0x0Cu
#define AHCI_PxIS               0x10u
#define AHCI_PxIE               0x14u
#define AHCI_PxCMD              0x18u
#define AHCI_PxTFD              0x20u
#define AHCI_PxSIG              0x24u
#define AHCI_PxSSTS             0x28u
#define AHCI_PxSCTL             0x2Cu
#define AHCI_PxSERR             0x30u
#define AHCI_PxSACT             0x34u
#define AHCI_PxCI               0x38u

#define AHCI_PxCMD_ST           (1u << 0)
#define AHCI_PxCMD_SUD          (1u << 1)
#define AHCI_PxCMD_POD          (1u << 2)
#define AHCI_PxCMD_FRE          (1u << 4)
#define AHCI_PxCMD_FR           (1u << 14)
#define AHCI_PxCMD_CR           (1u << 15)

#define AHCI_PxIS_DHRS          (1u << 0)
#define AHCI_PxIS_PSS           (1u << 1)
#define AHCI_PxIS_DSS           (1u << 2)
#define AHCI_PxIS_SDBS          (1u << 3)
#define AHCI_PxIS_IFS           (1u << 27)
#define AHCI_PxIS_HBDS          (1u << 28)
#define AHCI_PxIS_HBFS          (1u << 29)
#define AHCI_PxIS_TFES          (1u << 30)
#define AHCI_PxIS_ERR_MASK      (AHCI_PxIS_IFS | AHCI_PxIS_HBDS | AHCI_PxIS_HBFS | AHCI_PxIS_TFES)
#define AHCI_PxIE_MASK          (AHCI_PxIS_DHRS | AHCI_PxIS_PSS | AHCI_PxIS_DSS | \
                                 AHCI_PxIS_SDBS | AHCI_PxIS_ERR_MASK)

#define AHCI_PxTFD_ERR          0x01u
#define AHCI_PxTFD_DRQ          0x08u
#define AHCI_PxTFD_BSY          0x80u

#define AHCI_SIG_ATA            0x00000101u
#define AHCI_SIG_ATAPI          0xEB140101u

/* ATA commands */
#define ATA_CMD_READ_DMA        0xC8u
#define ATA_CMD_READ_DMA_EXT    0x25u
#define ATA_CMD_WRITE_DMA       0xCAu
#define ATA_CMD_WRITE_DMA_EXT   0x35u
#define ATA_CMD_FLUSH           0xE7u
#define ATA_CMD_FLUSH_EXT       0xEAu
#define ATA_CMD_IDENTIFY        0xECu

#define FIS_TYPE_REG_H2D        0x27u

#define AHCI_MAX_PORTS          6u
#define AHCI_PORT_DMA_BYTES     4096u
#define AHCI_DMA_BYTES          (AHCI_MAX_PORTS * AHCI_PORT_DMA_BYTES)
#define AHCI_MAX_PRDT           64u
#define AHCI_SECTOR_SIZE        512u

/* Error codes */
#define AHCI_OK                 0
#define AHCI_ERR_TIMEOUT        (-1)
#define AHCI_ERR_IO             (-2)
#define AHCI_ERR_PARAM          (-3)
#define AHCI_ERR_NOMEM          (-4)
#define AHCI_ERR_BUSY           (-5)
#define AHCI_ERR_NOT_READY      (-6)

typedef struct ahci_cmd_hdr {
    uint16_t flags;     /* [4:0]=CFL (dwords), [6]=W, [7]=P */
    uint16_t prdtl;
    uint32_t prdbc;
    uint32_t ctba;
    uint32_t ctbau;
    uint32_t rsvd[4];
} __attribute__((packed)) ahci_cmd_hdr_t;

typedef struct ahci_prdt_entry {
    uint32_t dba;
    uint32_t dbau;
    uint32_t rsvd;
    uint32_t dbc;       /* [21:0]=byte count - 1 (must be odd), [31]=I */
} __attribute__((packed)) ahci_prdt_entry_t;

typedef struct ahci_cmd_tbl {
    uint8_t           cfis[64];
    uint8_t           acmd[16];
    uint8_t           rsvd[48];
    ahci_prdt_entry_t prdt[AHCI_MAX_PRDT];
} __attribute__((packed)) ahci_cmd_tbl_t;

typedef struct ahci_sg_entry {
    uint64_t phys_addr;
    uint32_t len;
} ahci_sg_entry_t;

typedef struct ahci_port {
    uint8_t         implemented;
    uint8_t         present;
    uint8_t         lba48;
    uint8_t         port_num;
    uint64_t        sector_count;
    char            model[41];
    char            firmware[9];

    uint8_t        *dma_va;
    uint64_t        dma_phys;
    ahci_cmd_hdr_t *clb;
    uint8_t        *fb;
    ahci_cmd_tbl_t *ctbl;
    uint8_t        *scratch;
    uint64_t        clb_phys;
    uint64_t        fb_phys;
    uint64_t        ctbl_phys;
    uint64_t        scratch_phys;
} ahci_port_t;

typedef struct ahci_hba {
    volatile void  *mmio;
    uint32_t        cap;
    uint32_t        version;
    uint32_t        pi;
    uint8_t         can_64bit;
    uint8_t         num_present;

    uint8_t        *dma_va;
    uint64_t        dma_phys;
    uint8_t         dma_owned;
    uint8_t         dma_per_page;
    uint8_t        *port_dma_va[AHCI_MAX_PORTS];
    uint64_t        port_dma_phys[AHCI_MAX_PORTS];

    ahci_port_t     ports[AHCI_MAX_PORTS];

    /* Async single-in-flight tracking */
    uint8_t         async_active;
    uint8_t         async_port;
} ahci_hba_t;

void ahci_setup(ahci_hba_t *hba, volatile void *mmio);
void ahci_attach_dma(ahci_hba_t *hba, void *va_4k_aligned, uint64_t phys_4k_aligned);
void ahci_attach_dma_pages(ahci_hba_t *hba,
                           void *const port_va[AHCI_MAX_PORTS],
                           const uint64_t port_pa[AHCI_MAX_PORTS]);
int  ahci_init(ahci_hba_t *hba, int enable_irq);
void ahci_shutdown(ahci_hba_t *hba);

int  ahci_start_io_sg(ahci_hba_t *hba, uint8_t port, int is_write, uint64_t lba,
                      uint16_t blocks, const ahci_sg_entry_t *sg, uint32_t sg_count);
int  ahci_start_flush(ahci_hba_t *hba, uint8_t port);
int  ahci_handle_irq(ahci_hba_t *hba, int *completed_out, uint8_t *port_out, int *status_out);

int  ahci_rw_sg_sync(ahci_hba_t *hba, uint8_t port, int is_write, uint64_t lba,
                     uint16_t blocks, const ahci_sg_entry_t *sg, uint32_t sg_count);
int  ahci_rw_sync(ahci_hba_t *hba, uint8_t port, int is_write, uint64_t lba,
                  uint16_t blocks, void *buf);
int  ahci_flush_sync(ahci_hba_t *hba, uint8_t port);

#endif /* HWCORE_AHCI_CORE_H */
