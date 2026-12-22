/*
 * ahci_core.c - Portable SATA AHCI 1.0-1.3.1 Host Controller Core
 *
 * No OS headers, no locking, no floating point, no 64-bit division.
 */
#include "ahci_core.h"

static inline uint32_t ah_r32(ahci_hba_t *h, uint32_t off) { return osal_r32(h->mmio, off); }
static inline void     ah_w32(ahci_hba_t *h, uint32_t off, uint32_t v) { osal_w32(h->mmio, off, v); }

static inline uint32_t ah_pr32(ahci_hba_t *h, uint8_t p, uint32_t off) {
    return ah_r32(h, AHCI_PORT_BASE(p) + off);
}
static inline void ah_pw32(ahci_hba_t *h, uint8_t p, uint32_t off, uint32_t v) {
    ah_w32(h, AHCI_PORT_BASE(p) + off, v);
}

static void ah_copy_ata_str(char *dst, const uint16_t *words, size_t nwords) {
    size_t i, len = nwords * 2u;
    for (i = 0u; i < nwords; i++) {
        uint16_t w = words[i];
        dst[i * 2u + 0u] = (char)((w >> 8) & 0xFFu);
        dst[i * 2u + 1u] = (char)(w & 0xFFu);
    }
    while (len > 0u && (dst[len - 1u] == ' ' || dst[len - 1u] == '\0')) {
        len--;
    }
    dst[len] = '\0';
}

static void ah_port_stop(ahci_hba_t *h, uint8_t p) {
    uint32_t cmd = ah_pr32(h, p, AHCI_PxCMD);
    uint32_t i;
    cmd &= ~(AHCI_PxCMD_ST | AHCI_PxCMD_FRE);
    ah_pw32(h, p, AHCI_PxCMD, cmd);
    for (i = 0u; i < 500u; i++) {
        uint32_t cur = ah_pr32(h, p, AHCI_PxCMD);
        if ((cur & (AHCI_PxCMD_FR | AHCI_PxCMD_CR)) == 0u) {
            break;
        }
        osal_mdelay(1u);
    }
}

static void ah_port_start(ahci_hba_t *h, uint8_t p) {
    uint32_t i;
    for (i = 0u; i < 500u; i++) {
        if ((ah_pr32(h, p, AHCI_PxCMD) & AHCI_PxCMD_CR) == 0u) {
            break;
        }
        osal_mdelay(1u);
    }
    ah_pw32(h, p, AHCI_PxCMD, ah_pr32(h, p, AHCI_PxCMD) | AHCI_PxCMD_FRE | AHCI_PxCMD_SUD | AHCI_PxCMD_POD);
    ah_pw32(h, p, AHCI_PxCMD, ah_pr32(h, p, AHCI_PxCMD) | AHCI_PxCMD_ST);
}

static int ah_wait_tfd_ready(ahci_hba_t *h, uint8_t p, uint32_t timeout_ms) {
    uint32_t i;
    for (i = 0u; i < timeout_ms; i++) {
        uint32_t tfd = ah_pr32(h, p, AHCI_PxTFD);
        if ((tfd & (AHCI_PxTFD_BSY | AHCI_PxTFD_DRQ)) == 0u) {
            return AHCI_OK;
        }
        osal_mdelay(1u);
    }
    return AHCI_ERR_TIMEOUT;
}

static int ah_issue_slot0_sync(ahci_hba_t *h, uint8_t p, uint32_t timeout_ms) {
    uint32_t i;
    ah_pw32(h, p, AHCI_PxIS, 0xFFFFFFFFu);
    ah_pw32(h, p, AHCI_PxSERR, 0xFFFFFFFFu);
    osal_mb();
    ah_pw32(h, p, AHCI_PxCI, 1u);

    for (i = 0u; i < timeout_ms * 100u; i++) {
        uint32_t is = ah_pr32(h, p, AHCI_PxIS);
        uint32_t ci = ah_pr32(h, p, AHCI_PxCI);
        if (is & AHCI_PxIS_ERR_MASK) {
            ah_pw32(h, p, AHCI_PxIS, is);
            return AHCI_ERR_IO;
        }
        if ((ci & 1u) == 0u) {
            uint32_t tfd = ah_pr32(h, p, AHCI_PxTFD);
            ah_pw32(h, p, AHCI_PxIS, is);
            if (tfd & AHCI_PxTFD_ERR) {
                return AHCI_ERR_IO;
            }
            return AHCI_OK;
        }
        osal_udelay(10u);
    }
    return AHCI_ERR_TIMEOUT;
}

static int ah_identify_port(ahci_hba_t *h, ahci_port_t *pt) {
    ahci_cmd_hdr_t *hdr = &pt->clb[0];
    ahci_cmd_tbl_t *tbl = pt->ctbl;
    uint16_t *idw = (uint16_t *)pt->scratch;
    int rc;

    if (ah_wait_tfd_ready(h, pt->port_num, 500u) != AHCI_OK) {
        return AHCI_ERR_TIMEOUT;
    }

    memset(hdr, 0, sizeof(*hdr));
    memset(tbl, 0, sizeof(*tbl));
    memset(pt->scratch, 0, AHCI_SECTOR_SIZE);

    hdr->flags = 5u; /* 5 dwords = 20-byte Reg H2D FIS, direction = Read */
    hdr->prdtl = 1u;
    hdr->ctba  = (uint32_t)(pt->ctbl_phys & 0xFFFFFFFFu);
    hdr->ctbau = (uint32_t)(pt->ctbl_phys >> 32);

    tbl->cfis[0] = FIS_TYPE_REG_H2D;
    tbl->cfis[1] = 0x80u; /* Command bit */
    tbl->cfis[2] = ATA_CMD_IDENTIFY;
    tbl->cfis[7] = 0x00u;

    tbl->prdt[0].dba  = (uint32_t)(pt->scratch_phys & 0xFFFFFFFFu);
    tbl->prdt[0].dbau = (uint32_t)(pt->scratch_phys >> 32);
    tbl->prdt[0].dbc  = (AHCI_SECTOR_SIZE - 1u) | (1u << 31);

    rc = ah_issue_slot0_sync(h, pt->port_num, 1000u);
    if (rc != AHCI_OK) return rc;

    ah_copy_ata_str(pt->model,    idw + 27u, 20u);
    ah_copy_ata_str(pt->firmware, idw + 23u, 4u);

    if (idw[83] & (1u << 10)) {
        pt->lba48 = 1u;
        pt->sector_count = (uint64_t)idw[100] |
                           ((uint64_t)idw[101] << 16) |
                           ((uint64_t)idw[102] << 32) |
                           ((uint64_t)idw[103] << 48);
    } else {
        pt->lba48 = 0u;
        pt->sector_count = (uint64_t)idw[60] | ((uint64_t)idw[61] << 16);
    }
    return (pt->sector_count > 0u) ? AHCI_OK : AHCI_ERR_NOT_READY;
}

void ahci_setup(ahci_hba_t *hba, volatile void *mmio) {
    memset(hba, 0, sizeof(*hba));
    hba->mmio = mmio;
}

void ahci_attach_dma(ahci_hba_t *hba, void *va_4k_aligned, uint64_t phys_4k_aligned) {
    hba->dma_va = (uint8_t *)va_4k_aligned;
    hba->dma_phys = phys_4k_aligned;
    hba->dma_owned = 0u;
    hba->dma_per_page = 0u;
}

void ahci_attach_dma_pages(ahci_hba_t *hba,
                           void *const port_va[AHCI_MAX_PORTS],
                           const uint64_t port_pa[AHCI_MAX_PORTS])
{
    uint8_t p;
    hba->dma_va = NULL;
    hba->dma_phys = 0u;
    hba->dma_owned = 0u;
    hba->dma_per_page = 1u;
    for (p = 0u; p < AHCI_MAX_PORTS; p++) {
        hba->port_dma_va[p] = (uint8_t *)port_va[p];
        hba->port_dma_phys[p] = port_pa[p];
    }
}

int ahci_init(ahci_hba_t *h, int enable_irq) {
    uint32_t ghc, cap2, i;
    uint8_t p;

    if (!h || !h->mmio) return AHCI_ERR_PARAM;

    h->num_present = 0u;
    h->async_active = 0u;

    h->cap = ah_r32(h, AHCI_REG_CAP);
    if (h->cap == 0xFFFFFFFFu) return AHCI_ERR_IO;
    h->version = ah_r32(h, AHCI_REG_VS);
    h->can_64bit = (h->cap & AHCI_CAP_S64A) ? 1u : 0u;

    /* Allocate 6x4KiB DMA memory if caller didn't supply contiguous or per-port pages */
    if (!h->dma_per_page) {
        if (!h->dma_va) {
            uint64_t phys = 0u;
            void *va = osal_dma_alloc(AHCI_DMA_BYTES, 4096u, &phys);
            if (!va || phys == 0u) return AHCI_ERR_NOMEM;
            h->dma_va = (uint8_t *)va;
            h->dma_phys = phys;
            h->dma_owned = 1u;
        }
        memset(h->dma_va, 0, AHCI_DMA_BYTES);
    } else {
        for (p = 0u; p < AHCI_MAX_PORTS; p++) {
            if (h->port_dma_va[p] != NULL) {
                memset(h->port_dma_va[p], 0, AHCI_PORT_DMA_BYTES);
            }
        }
    }

    /* Enable AHCI mode */
    ghc = ah_r32(h, AHCI_REG_GHC);
    ah_w32(h, AHCI_REG_GHC, ghc | AHCI_GHC_AE);

    /* BIOS/OS Handoff if supported */
    cap2 = ah_r32(h, AHCI_REG_CAP2);
    if (cap2 != 0xFFFFFFFFu && (cap2 & AHCI_CAP2_BOH)) {
        uint32_t bohc = ah_r32(h, AHCI_REG_BOHC);
        ah_w32(h, AHCI_REG_BOHC, bohc | AHCI_BOHC_OOS);
        for (i = 0u; i < 200u; i++) {
            bohc = ah_r32(h, AHCI_REG_BOHC);
            if ((bohc & AHCI_BOHC_BOS) == 0u) break;
            osal_mdelay(1u);
        }
    }

    /* HBA Reset */
    ah_w32(h, AHCI_REG_GHC, AHCI_GHC_AE | AHCI_GHC_HR);
    for (i = 0u; i < 1000u; i++) {
        if ((ah_r32(h, AHCI_REG_GHC) & AHCI_GHC_HR) == 0u) break;
        osal_mdelay(1u);
    }
    ah_w32(h, AHCI_REG_GHC, AHCI_GHC_AE);

    h->pi = ah_r32(h, AHCI_REG_PI);
    ah_w32(h, AHCI_REG_IS, 0xFFFFFFFFu);

    for (p = 0u; p < AHCI_MAX_PORTS; p++) {
        ahci_port_t *pt = &h->ports[p];
        uint32_t ssts, sig;

        memset(pt, 0, sizeof(*pt));
        pt->port_num = p;
        if ((h->pi & (1u << p)) == 0u) continue;
        pt->implemented = 1u;

        if (!h->dma_per_page) {
            pt->dma_va   = h->dma_va + (uint32_t)p * AHCI_PORT_DMA_BYTES;
            pt->dma_phys = h->dma_phys + (uint64_t)p * AHCI_PORT_DMA_BYTES;
        } else {
            if (!h->port_dma_va[p] || h->port_dma_phys[p] == 0u) {
                continue;
            }
            pt->dma_va   = h->port_dma_va[p];
            pt->dma_phys = h->port_dma_phys[p];
        }
        pt->clb          = (ahci_cmd_hdr_t *)(pt->dma_va + 0x000u);
        pt->fb           = (uint8_t *)       (pt->dma_va + 0x400u);
        pt->ctbl         = (ahci_cmd_tbl_t *)(pt->dma_va + 0x500u);
        pt->scratch      = (uint8_t *)       (pt->dma_va + 0xE00u);
        pt->clb_phys     = pt->dma_phys + 0x000u;
        pt->fb_phys      = pt->dma_phys + 0x400u;
        pt->ctbl_phys    = pt->dma_phys + 0x500u;
        pt->scratch_phys = pt->dma_phys + 0xE00u;

        ah_port_stop(h, p);
        ah_pw32(h, p, AHCI_PxIE, 0u);
        ah_pw32(h, p, AHCI_PxCLB,  (uint32_t)(pt->clb_phys & 0xFFFFFFFFu));
        ah_pw32(h, p, AHCI_PxCLBU, (uint32_t)(pt->clb_phys >> 32));
        ah_pw32(h, p, AHCI_PxFB,   (uint32_t)(pt->fb_phys & 0xFFFFFFFFu));
        ah_pw32(h, p, AHCI_PxFBU,  (uint32_t)(pt->fb_phys >> 32));
        ah_pw32(h, p, AHCI_PxSERR, 0xFFFFFFFFu);
        ah_pw32(h, p, AHCI_PxIS,   0xFFFFFFFFu);

        ssts = ah_pr32(h, p, AHCI_PxSSTS);
        if ((ssts & 0x0Fu) != 3u) {
            continue; /* No SATA device connected */
        }

        ah_port_start(h, p);
        (void)ah_wait_tfd_ready(h, p, 300u);

        sig = ah_pr32(h, p, AHCI_PxSIG);
        if (sig != AHCI_SIG_ATA && sig != 0xFFFFFFFFu && sig != 0u) {
            continue; /* Non-ATA (e.g. ATAPI) */
        }

        if (ah_identify_port(h, pt) == AHCI_OK) {
            pt->present = 1u;
            h->num_present++;
            if (enable_irq) {
                ah_pw32(h, p, AHCI_PxIE, AHCI_PxIE_MASK);
            }
            osal_log("ahci: port %u ready: model='%s' lba48=%u sectors=%u\n",
                     p, pt->model, pt->lba48, (uint32_t)pt->sector_count);
        }
    }

    ah_w32(h, AHCI_REG_IS, 0xFFFFFFFFu);
    if (enable_irq) {
        ah_w32(h, AHCI_REG_GHC, AHCI_GHC_AE | AHCI_GHC_IE);
    }

    osal_log("ahci: init ok: v%u.%u pi=0x%x present=%u\n",
             h->version >> 16, h->version & 0xFFFFu, h->pi, h->num_present);
    return AHCI_OK;
}

void ahci_shutdown(ahci_hba_t *h) {
    uint8_t p;
    if (!h) return;
    if (h->mmio) {
        ah_w32(h, AHCI_REG_GHC, AHCI_GHC_AE);
        for (p = 0u; p < AHCI_MAX_PORTS; p++) {
            if (h->ports[p].implemented) {
                ah_pw32(h, p, AHCI_PxIE, 0u);
                ah_port_stop(h, p);
            }
        }
    }
    if (h->dma_owned && h->dma_va) {
        osal_dma_free(h->dma_va, AHCI_DMA_BYTES);
        h->dma_va = NULL;
        h->dma_phys = 0u;
        h->dma_owned = 0u;
    }
    h->async_active = 0u;
}

int ahci_start_io_sg(ahci_hba_t *h, uint8_t port, int is_write, uint64_t lba,
                     uint16_t blocks, const ahci_sg_entry_t *sg, uint32_t sg_count)
{
    ahci_port_t *pt;
    ahci_cmd_hdr_t *hdr;
    ahci_cmd_tbl_t *tbl;
    uint32_t i, prd_idx = 0u;
    uint32_t expected_bytes;

    if (!h || port >= AHCI_MAX_PORTS || !h->ports[port].present) return AHCI_ERR_NOT_READY;
    if (h->async_active) return AHCI_ERR_BUSY;
    if (blocks == 0u || !sg || sg_count == 0u) return AHCI_ERR_PARAM;

    pt = &h->ports[port];
    if (lba >= pt->sector_count || (uint64_t)blocks > pt->sector_count - lba) {
        return AHCI_ERR_PARAM;
    }
    if (ah_wait_tfd_ready(h, port, 100u) != AHCI_OK) {
        return AHCI_ERR_BUSY;
    }

    expected_bytes = (uint32_t)blocks * AHCI_SECTOR_SIZE;
    hdr = &pt->clb[0];
    tbl = pt->ctbl;
    memset(hdr, 0, sizeof(*hdr));
    memset(tbl, 0, sizeof(*tbl));

    for (i = 0u; i < sg_count && expected_bytes > 0u; i++) {
        uint64_t addr = sg[i].phys_addr;
        uint32_t len = sg[i].len;
        if (len > expected_bytes) len = expected_bytes;
        if (len == 0u) continue;
        if ((addr & 1u) != 0u || (len & 1u) != 0u) return AHCI_ERR_PARAM;
        if (!h->can_64bit && (addr >> 32) != 0u) return AHCI_ERR_PARAM;
        while (len > 0u) {
            uint32_t chunk = (len > 0x400000u) ? 0x400000u : len;
            if (prd_idx >= AHCI_MAX_PRDT) return AHCI_ERR_NOMEM;
            tbl->prdt[prd_idx].dba  = (uint32_t)(addr & 0xFFFFFFFFu);
            tbl->prdt[prd_idx].dbau = (uint32_t)(addr >> 32);
            tbl->prdt[prd_idx].dbc  = (chunk - 1u);
            prd_idx++;
            addr += chunk;
            len -= chunk;
            expected_bytes -= chunk;
        }
    }
    if (prd_idx == 0u || expected_bytes != 0u) return AHCI_ERR_PARAM;
    tbl->prdt[prd_idx - 1u].dbc |= (1u << 31); /* Interrupt on completion */

    hdr->flags = 5u | (is_write ? (1u << 6) : 0u);
    hdr->prdtl = (uint16_t)prd_idx;
    hdr->ctba  = (uint32_t)(pt->ctbl_phys & 0xFFFFFFFFu);
    hdr->ctbau = (uint32_t)(pt->ctbl_phys >> 32);

    tbl->cfis[0] = FIS_TYPE_REG_H2D;
    tbl->cfis[1] = 0x80u;
    if (pt->lba48) {
        tbl->cfis[2]  = is_write ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT;
        tbl->cfis[4]  = (uint8_t)(lba & 0xFFu);
        tbl->cfis[5]  = (uint8_t)((lba >> 8) & 0xFFu);
        tbl->cfis[6]  = (uint8_t)((lba >> 16) & 0xFFu);
        tbl->cfis[7]  = 0x40u; /* LBA mode */
        tbl->cfis[8]  = (uint8_t)((lba >> 24) & 0xFFu);
        tbl->cfis[9]  = (uint8_t)((lba >> 32) & 0xFFu);
        tbl->cfis[10] = (uint8_t)((lba >> 40) & 0xFFu);
        tbl->cfis[12] = (uint8_t)(blocks & 0xFFu);
        tbl->cfis[13] = (uint8_t)((blocks >> 8) & 0xFFu);
    } else {
        tbl->cfis[2]  = is_write ? ATA_CMD_WRITE_DMA : ATA_CMD_READ_DMA;
        tbl->cfis[4]  = (uint8_t)(lba & 0xFFu);
        tbl->cfis[5]  = (uint8_t)((lba >> 8) & 0xFFu);
        tbl->cfis[6]  = (uint8_t)((lba >> 16) & 0xFFu);
        tbl->cfis[7]  = (uint8_t)(0x40u | ((lba >> 24) & 0x0Fu));
        tbl->cfis[12] = (uint8_t)(blocks & 0xFFu);
    }

    ah_pw32(h, port, AHCI_PxIS, 0xFFFFFFFFu);
    ah_pw32(h, port, AHCI_PxSERR, 0xFFFFFFFFu);
    h->async_active = 1u;
    h->async_port = port;
    osal_mb();
    ah_pw32(h, port, AHCI_PxCI, 1u);
    return AHCI_OK;
}

int ahci_start_flush(ahci_hba_t *h, uint8_t port) {
    ahci_port_t *pt;
    ahci_cmd_hdr_t *hdr;
    ahci_cmd_tbl_t *tbl;

    if (!h || port >= AHCI_MAX_PORTS || !h->ports[port].present) return AHCI_ERR_NOT_READY;
    if (h->async_active) return AHCI_ERR_BUSY;
    if (ah_wait_tfd_ready(h, port, 100u) != AHCI_OK) return AHCI_ERR_BUSY;

    pt = &h->ports[port];
    hdr = &pt->clb[0];
    tbl = pt->ctbl;
    memset(hdr, 0, sizeof(*hdr));
    memset(tbl, 0, sizeof(*tbl));

    hdr->flags = 5u;
    hdr->prdtl = 0u;
    hdr->ctba  = (uint32_t)(pt->ctbl_phys & 0xFFFFFFFFu);
    hdr->ctbau = (uint32_t)(pt->ctbl_phys >> 32);

    tbl->cfis[0] = FIS_TYPE_REG_H2D;
    tbl->cfis[1] = 0x80u;
    tbl->cfis[2] = pt->lba48 ? ATA_CMD_FLUSH_EXT : ATA_CMD_FLUSH;
    tbl->cfis[7] = 0x40u;

    ah_pw32(h, port, AHCI_PxIS, 0xFFFFFFFFu);
    h->async_active = 1u;
    h->async_port = port;
    osal_mb();
    ah_pw32(h, port, AHCI_PxCI, 1u);
    return AHCI_OK;
}

int ahci_handle_irq(ahci_hba_t *h, int *completed_out, uint8_t *port_out, int *status_out) {
    uint32_t gis;
    int serviced = 0;

    if (completed_out) *completed_out = 0;
    if (port_out) *port_out = 0u;
    if (status_out) *status_out = AHCI_OK;
    if (!h || !h->mmio) return 0;

    gis = ah_r32(h, AHCI_REG_IS);
    if (gis == 0u && !h->async_active) return 0;

    if (gis != 0u) {
        uint8_t p;
        serviced = 1;
        for (p = 0u; p < AHCI_MAX_PORTS; p++) {
            if (gis & (1u << p)) {
                uint32_t pis = ah_pr32(h, p, AHCI_PxIS);
                ah_pw32(h, p, AHCI_PxIS, pis);
                if (h->async_active && h->async_port == p) {
                    if (pis & AHCI_PxIS_ERR_MASK) {
                        h->async_active = 0u;
                        if (completed_out) *completed_out = 1;
                        if (port_out) *port_out = p;
                        if (status_out) *status_out = AHCI_ERR_IO;
                    } else if ((ah_pr32(h, p, AHCI_PxCI) & 1u) == 0u) {
                        uint32_t tfd = ah_pr32(h, p, AHCI_PxTFD);
                        h->async_active = 0u;
                        if (completed_out) *completed_out = 1;
                        if (port_out) *port_out = p;
                        if (status_out) *status_out = (tfd & AHCI_PxTFD_ERR) ? AHCI_ERR_IO : AHCI_OK;
                    }
                }
            }
        }
        ah_w32(h, AHCI_REG_IS, gis);
    } else if (h->async_active) {
        uint8_t p = h->async_port;
        uint32_t pis = ah_pr32(h, p, AHCI_PxIS);
        uint32_t ci = ah_pr32(h, p, AHCI_PxCI);
        if ((pis & AHCI_PxIS_ERR_MASK) || (ci & 1u) == 0u) {
            uint32_t tfd = ah_pr32(h, p, AHCI_PxTFD);
            if (pis) ah_pw32(h, p, AHCI_PxIS, pis);
            h->async_active = 0u;
            if (completed_out) *completed_out = 1;
            if (port_out) *port_out = p;
            if (status_out) {
                *status_out = ((pis & AHCI_PxIS_ERR_MASK) || (tfd & AHCI_PxTFD_ERR))
                              ? AHCI_ERR_IO : AHCI_OK;
            }
            /* Note: do NOT set serviced=1 when GHC.IS==0, so shared PCI INTx is not stolen. */
        }
    }

    return serviced;
}

static int ah_poll_async_sync(ahci_hba_t *h) {
    uint32_t timeout;
    for (timeout = 0u; timeout < 500000u; timeout++) {
        int done = 0, st = AHCI_OK;
        (void)ahci_handle_irq(h, &done, NULL, &st);
        if (done) return st;
        osal_udelay(10u);
    }
    h->async_active = 0u;
    return AHCI_ERR_TIMEOUT;
}

int ahci_rw_sg_sync(ahci_hba_t *h, uint8_t port, int is_write, uint64_t lba,
                    uint16_t blocks, const ahci_sg_entry_t *sg, uint32_t sg_count)
{
    int rc = ahci_start_io_sg(h, port, is_write, lba, blocks, sg, sg_count);
    if (rc != AHCI_OK) return rc;
    return ah_poll_async_sync(h);
}

int ahci_rw_sync(ahci_hba_t *h, uint8_t port, int is_write, uint64_t lba,
                 uint16_t blocks, void *buf)
{
    ahci_sg_entry_t sg[64];
    uint32_t sg_count = 0u;
    uint8_t *p = (uint8_t *)buf;
    uint32_t rem;

    if (!h || !buf || blocks == 0u) return AHCI_ERR_PARAM;
    rem = (uint32_t)blocks * AHCI_SECTOR_SIZE;
    while (rem > 0u) {
        uintptr_t va = (uintptr_t)p;
        uint32_t off = (uint32_t)(va & 0xFFFu);
        uint32_t chunk = 4096u - off;
        if (chunk > rem) chunk = rem;
        if (sg_count >= 64u) return AHCI_ERR_NOMEM;
        sg[sg_count].phys_addr = osal_virt_to_phys(p);
        sg[sg_count].len = chunk;
        sg_count++;
        p += chunk;
        rem -= chunk;
    }
    return ahci_rw_sg_sync(h, port, is_write, lba, blocks, sg, sg_count);
}

int ahci_flush_sync(ahci_hba_t *h, uint8_t port) {
    int rc = ahci_start_flush(h, port);
    if (rc != AHCI_OK) return rc;
    return ah_poll_async_sync(h);
}
