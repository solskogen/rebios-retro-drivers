/*
 * nvme_core.c - Portable NVMe 1.0-1.4 Host Controller Core
 *
 * No OS headers, no locking, no floating point, no 64-bit division.
 */
#include "nvme_core.h"

static inline uint32_t nv_r32(nvme_dev_t *d, uint32_t off) { return osal_r32(d->mmio, off); }
static inline void     nv_w32(nvme_dev_t *d, uint32_t off, uint32_t v) { osal_w32(d->mmio, off, v); }

static inline void nv_w64(nvme_dev_t *d, uint32_t off, uint64_t v) {
    nv_w32(d, off, (uint32_t)(v & 0xFFFFFFFFu));
    nv_w32(d, off + 4u, (uint32_t)(v >> 32));
}

static inline void nv_ring_sq_db(nvme_dev_t *d, uint16_t qid, uint16_t tail) {
    uint32_t off = NVME_REG_DBS + (uint32_t)(2u * qid) * d->dstrd_bytes;
    osal_mb();
    nv_w32(d, off, (uint32_t)tail);
}

static inline void nv_ring_cq_db(nvme_dev_t *d, uint16_t qid, uint16_t head) {
    uint32_t off = NVME_REG_DBS + (uint32_t)(2u * qid + 1u) * d->dstrd_bytes;
    nv_w32(d, off, (uint32_t)head);
}

static void nv_copy_trim(char *dst, const uint8_t *src, size_t len) {
    size_t i = len;
    while (i > 0u && (src[i - 1u] == ' ' || src[i - 1u] == 0u)) {
        i--;
    }
    if (i > 0u) {
        memcpy(dst, src, i);
    }
    dst[i] = '\0';
}

static int nv_wait_rdy(nvme_dev_t *d, uint32_t want_rdy) {
    uint32_t elapsed = 0u;
    uint32_t limit = d->timeout_ms ? d->timeout_ms : 5000u;
    while (elapsed < limit) {
        uint32_t csts = nv_r32(d, NVME_REG_CSTS);
        if (csts == 0xFFFFFFFFu) {
            return NVME_ERR_IO;
        }
        if (want_rdy && (csts & NVME_CSTS_CFS)) {
            osal_log("nvme: controller fatal status CSTS=0x%08x\n", csts);
            return NVME_ERR_IO;
        }
        if (((csts & NVME_CSTS_RDY) ? 1u : 0u) == want_rdy) {
            return NVME_OK;
        }
        osal_mdelay(1u);
        elapsed++;
    }
    osal_log("nvme: timeout waiting for CSTS.RDY=%u (CSTS=0x%08x)\n",
             want_rdy, nv_r32(d, NVME_REG_CSTS));
    return NVME_ERR_TIMEOUT;
}

static int nv_submit_admin_sync(nvme_dev_t *d, const nvme_sqe_t *cmd, uint32_t *result_out) {
    nvme_sqe_t sqe = *cmd;
    uint16_t cid = ++d->next_cid;
    uint32_t timeout;

    if (cid == 0u) cid = ++d->next_cid;
    sqe.cid = cid;

    d->asq[d->asq_tail] = sqe;
    d->asq_tail = (uint16_t)((d->asq_tail + 1u) % d->admin_depth);
    nv_ring_sq_db(d, 0u, d->asq_tail);

    for (timeout = 0u; timeout < 500000u; timeout++) {
        volatile nvme_cqe_t *cqe = &d->acq[d->acq_head];
        uint16_t status;
        osal_mb();
        status = cqe->status;
        if ((status & 1u) == d->acq_phase) {
            uint16_t sc, got_cid;
            uint32_t res;
            osal_mb(); /* ensure cid/result read strictly after phase bit observed */
            sc = (uint16_t)(status >> 1);
            got_cid = cqe->cid;
            res = cqe->result;

            d->acq_head = (uint16_t)(d->acq_head + 1u);
            if (d->acq_head >= d->admin_depth) {
                d->acq_head = 0u;
                d->acq_phase ^= 1u;
            }
            nv_ring_cq_db(d, 0u, d->acq_head);

            if (got_cid != cid) {
                continue;
            }
            d->last_status = sc;
            if (result_out) *result_out = res;
            if (sc != 0u) {
                osal_log("nvme: admin op=0x%02x failed status=0x%04x\n", cmd->opcode, sc);
                return NVME_ERR_IO;
            }
            return NVME_OK;
        }
        osal_udelay(10u);
    }

    osal_log("nvme: admin op=0x%02x timeout\n", cmd->opcode);
    return NVME_ERR_TIMEOUT;
}

static int nv_build_prps_slice(uint64_t *prp_va, uint64_t prp_phys, uint32_t max_entries,
                               const nvme_sg_entry_t *sg, uint32_t sg_count,
                               uint32_t expected_bytes, uint64_t *prp1_out, uint64_t *prp2_out)
{
    uint32_t i;
    uint32_t remaining = expected_bytes;
    uint32_t page_count = 0u;
    uint64_t prp1 = 0u;

    if (!sg || sg_count == 0u || expected_bytes == 0u || !prp_va || max_entries == 0u) {
        return NVME_ERR_PARAM;
    }

    for (i = 0u; i < sg_count && remaining > 0u; i++) {
        uint64_t addr = sg[i].phys_addr;
        uint32_t len = sg[i].len;
        if (len == 0u) continue;
        if (len > remaining) len = remaining;

        if (prp1 == 0u) {
            uint32_t first_off = (uint32_t)(addr & NVME_PAGE_MASK);
            uint32_t first_chunk = NVME_PAGE_SIZE - first_off;
            /* NVMe Base Spec 4.3: PRP1 must be DWORD-aligned (bits [1:0] == 0) */
            if ((first_off & 3u) != 0u) {
                return NVME_ERR_UNALIGNED;
            }
            prp1 = addr;
            if (len <= first_chunk) {
                remaining -= len;
                if (remaining > 0u && ((addr + len) & NVME_PAGE_MASK) != 0u) {
                    return NVME_ERR_UNALIGNED;
                }
                continue;
            }
            addr += first_chunk;
            len -= first_chunk;
            remaining -= first_chunk;
        }

        if ((addr & NVME_PAGE_MASK) != 0u) {
            return NVME_ERR_UNALIGNED;
        }

        while (len > 0u) {
            uint32_t chunk = (len > NVME_PAGE_SIZE) ? NVME_PAGE_SIZE : len;
            if (page_count >= max_entries) {
                return NVME_ERR_UNALIGNED;
            }
            prp_va[page_count++] = addr;
            addr += chunk;
            len -= chunk;
            remaining -= chunk;
            if (remaining > 0u && chunk < NVME_PAGE_SIZE) {
                return NVME_ERR_UNALIGNED;
            }
        }
    }

    if (prp1 == 0u || remaining != 0u) {
        return NVME_ERR_PARAM;
    }

    *prp1_out = prp1;
    if (page_count == 0u) {
        *prp2_out = 0u;
    } else if (page_count == 1u) {
        *prp2_out = prp_va[0];
    } else {
        osal_mb();
        *prp2_out = prp_phys;
    }
    return NVME_OK;
}

void nvme_setup(nvme_dev_t *dev, volatile void *mmio) {
    memset(dev, 0, sizeof(*dev));
    dev->mmio = mmio;
    dev->block_size = 512u;
    dev->lba_shift = 9u;
}

void nvme_attach_dma(nvme_dev_t *dev, void *va_4k_aligned, uint64_t phys_4k_aligned) {
    dev->dma_va = (uint8_t *)va_4k_aligned;
    dev->dma_phys = phys_4k_aligned;
    dev->dma_owned = 0u;
    dev->dma_per_page = 0u;
    dev->prp_list_max = NVME_PRP_LIST_MAX;
}

void nvme_attach_dma_pages(nvme_dev_t *dev,
                           void *asq_va, uint64_t asq_pa,
                           void *acq_va, uint64_t acq_pa,
                           void *iosq_va, uint64_t iosq_pa,
                           void *iocq_va, uint64_t iocq_pa,
                           void *scratch_va, uint64_t scratch_pa,
                           void *prp_va, uint64_t prp_pa,
                           uint32_t prp_entries)
{
    dev->dma_va = NULL;
    dev->dma_phys = 0u;
    dev->dma_owned = 0u;
    dev->dma_per_page = 1u;

    dev->asq          = (nvme_sqe_t *)asq_va;
    dev->acq          = (nvme_cqe_t *)acq_va;
    dev->iosq         = (nvme_sqe_t *)iosq_va;
    dev->iocq         = (nvme_cqe_t *)iocq_va;
    dev->scratch_va    = (uint8_t *)scratch_va;
    dev->prp_list_va   = (uint64_t *)prp_va;
    dev->prp_list2_va  = NULL;

    dev->asq_phys       = asq_pa;
    dev->acq_phys       = acq_pa;
    dev->iosq_phys      = iosq_pa;
    dev->iocq_phys      = iocq_pa;
    dev->scratch_phys   = scratch_pa;
    dev->prp_list_phys  = prp_pa;
    dev->prp_list2_phys = 0u;
    dev->prp_list_max   = prp_entries;
}

void nvme_attach_second_prp_page(nvme_dev_t *dev, void *prp2_va, uint64_t prp2_pa) {
    if (!dev) return;
    dev->prp_list2_va   = (uint64_t *)prp2_va;
    dev->prp_list2_phys = prp2_pa;
}

static void nv_bind_dma_pages(nvme_dev_t *d) {
    d->asq           = (nvme_sqe_t *)(d->dma_va + 0u * NVME_PAGE_SIZE);
    d->acq           = (nvme_cqe_t *)(d->dma_va + 1u * NVME_PAGE_SIZE);
    d->iosq          = (nvme_sqe_t *)(d->dma_va + 2u * NVME_PAGE_SIZE);
    d->iocq          = (nvme_cqe_t *)(d->dma_va + 3u * NVME_PAGE_SIZE);
    d->scratch_va    = (uint8_t *)   (d->dma_va + 4u * NVME_PAGE_SIZE);
    d->prp_list_va   = (uint64_t *)  (d->dma_va + 5u * NVME_PAGE_SIZE);
    d->prp_list2_va  = (uint64_t *)  (d->dma_va + 6u * NVME_PAGE_SIZE);

    d->asq_phys       = d->dma_phys + 0u * NVME_PAGE_SIZE;
    d->acq_phys       = d->dma_phys + 1u * NVME_PAGE_SIZE;
    d->iosq_phys      = d->dma_phys + 2u * NVME_PAGE_SIZE;
    d->iocq_phys      = d->dma_phys + 3u * NVME_PAGE_SIZE;
    d->scratch_phys   = d->dma_phys + 4u * NVME_PAGE_SIZE;
    d->prp_list_phys  = d->dma_phys + 5u * NVME_PAGE_SIZE;
    d->prp_list2_phys = d->dma_phys + 6u * NVME_PAGE_SIZE;
    d->prp_list_max   = NVME_PRP_LIST_MAX;
}

int nvme_init(nvme_dev_t *d, int enable_irq) {
    uint32_t cap_lo, cap_hi, to_raw, dstrd, mpsmin, cap_css, css_bits, cc, nn, nsid;
    nvme_sqe_t cmd;
    int rc;

    if (!d || !d->mmio) return NVME_ERR_PARAM;

    d->ready = 0u;
    d->vwc_present = 0u;
    d->dsm_supported = 0u;
    d->npss = 0u;
    d->apsta = 0u;
    d->power_state = 0xFFu;
    d->hmpre = 0u;
    d->async_active = 0u;
    d->cq_dirty = 0u;

    cap_lo = nv_r32(d, NVME_REG_CAP_LO);
    cap_hi = nv_r32(d, NVME_REG_CAP_HI);
    if (cap_lo == 0xFFFFFFFFu && cap_hi == 0xFFFFFFFFu) {
        return NVME_ERR_IO;
    }

    mpsmin = (cap_hi >> 16) & 0x0Fu;
    if (mpsmin > 0u) {
        osal_log("nvme: unsupported CAP.MPSMIN=%u (>4 KiB)\n", mpsmin);
        return NVME_ERR_NOT_READY;
    }
    cap_css = (cap_hi >> 5) & 0xFFu;
    if ((cap_css & NVME_CAP_CSS_NVM) == 0u && (cap_css & NVME_CAP_CSS_CSI) != 0u) {
        css_bits = NVME_CC_CSS_CSI;
    } else {
        css_bits = NVME_CC_CSS_NVM;
    }

    d->version = nv_r32(d, NVME_REG_VS);
    {
        uint32_t mqes = (cap_lo & 0xFFFFu) + 1u;
        d->max_q_entries = (mqes > 0xFFFFu) ? 0xFFFFu : (uint16_t)mqes;
    }
    to_raw = (cap_lo >> 24) & 0xFFu;
    d->timeout_ms = (to_raw > 0u) ? (to_raw * 500u) : 5000u;
    if (d->timeout_ms < 5000u) d->timeout_ms = 5000u;
    dstrd = cap_hi & 0x0Fu;
    d->dstrd_bytes = 4u << dstrd;

    d->admin_depth = NVME_ADMIN_Q_DEPTH;
    d->io_depth = (d->max_q_entries < NVME_IO_Q_DEPTH) ? d->max_q_entries : NVME_IO_Q_DEPTH;
    if (d->io_depth < 2u) d->io_depth = 2u;

    /* Allocate contiguous DMA region if caller didn't supply contiguous or per-page DMA */
    if (!d->dma_per_page) {
        if (!d->dma_va) {
            uint64_t phys = 0u;
            void *va = osal_dma_alloc(NVME_DMA_BYTES, NVME_PAGE_SIZE, &phys);
            if (!va || phys == 0u) {
                return NVME_ERR_NOMEM;
            }
            d->dma_va = (uint8_t *)va;
            d->dma_phys = phys;
            d->dma_owned = 1u;
        }
        nv_bind_dma_pages(d);
    } else if (!d->asq || !d->acq || !d->iosq || !d->iocq || !d->scratch_va ||
               !d->prp_list_va || d->prp_list_max == 0u) {
        return NVME_ERR_NOMEM;
    }

    /* Mask all legacy interrupts during setup */
    nv_w32(d, NVME_REG_INTMS, 0xFFFFFFFFu);

    /* 1. Disable controller (clearing both EN and any prior SHN bits per Linux
     *    nvme_disable_ctrl & NVMe 1.4 Sec 7.6.2) and wait for CSTS.RDY == 0 */
    cc = nv_r32(d, NVME_REG_CC);
    if (cc != 0xFFFFFFFFu && (cc & (NVME_CC_ENABLE | NVME_CC_SHN_MASK)) != 0u) {
        nv_w32(d, NVME_REG_CC, cc & ~(NVME_CC_ENABLE | NVME_CC_SHN_MASK));
    }
    rc = nv_wait_rdy(d, 0u);
    if (rc != NVME_OK) return rc;

    /* 2. Zero queue rings and program AQA/ASQ/ACQ */
    if (!d->dma_per_page) {
        memset(d->dma_va, 0, NVME_DMA_BYTES);
    } else {
        memset(d->asq, 0, NVME_PAGE_SIZE);
        memset(d->acq, 0, NVME_PAGE_SIZE);
        memset(d->iosq, 0, NVME_PAGE_SIZE);
        memset(d->iocq, 0, NVME_PAGE_SIZE);
        memset(d->scratch_va, 0, NVME_PAGE_SIZE);
        memset(d->prp_list_va, 0, (size_t)d->prp_list_max * sizeof(uint64_t));
        if (d->prp_list2_va) {
            memset(d->prp_list2_va, 0, NVME_PAGE_SIZE);
        }
    }
    d->asq_tail = 0u;
    d->acq_head = 0u;
    d->acq_phase = 1u;
    d->iosq_tail = 0u;
    d->iocq_head = 0u;
    d->iocq_phase = 1u;
    d->next_cid = 0u;

    nv_w32(d, NVME_REG_AQA,
           (((uint32_t)(d->admin_depth - 1u)) << 16) | (uint32_t)(d->admin_depth - 1u));
    nv_w64(d, NVME_REG_ASQ_LO, d->asq_phys);
    nv_w64(d, NVME_REG_ACQ_LO, d->acq_phys);

    /* 3. Program CC config with EN=0 first (clearing any prior SHN shutdown bits),
     *    then enable controller and wait for CSTS.RDY == 1 (Linux nvme_enable_ctrl). */
    cc = css_bits | NVME_CC_MPS_4K | NVME_CC_AMS_RR |
         NVME_CC_SHN_NONE | NVME_CC_IOSQES | NVME_CC_IOCQES;
    nv_w32(d, NVME_REG_CC, cc);
    nv_w32(d, NVME_REG_CC, cc | NVME_CC_ENABLE);
    rc = nv_wait_rdy(d, 1u);
    if (rc != NVME_OK) return rc;

    /* 4. Identify Controller (CNS = 1) */
    memset(d->scratch_va, 0, NVME_PAGE_SIZE);
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_IDENTIFY;
    cmd.prp1 = d->scratch_phys;
    cmd.cdw10 = 1u; /* CNS = 1: Identify Controller */
    rc = nv_submit_admin_sync(d, &cmd, NULL);
    if (rc != NVME_OK) return rc;

    nv_copy_trim(d->serial,   d->scratch_va + 4u,  20u);
    nv_copy_trim(d->model,    d->scratch_va + 24u, 40u);
    nv_copy_trim(d->firmware, d->scratch_va + 64u, 8u);
    d->npss = d->scratch_va[263];
    d->apsta = (d->scratch_va[265] & 1u) ? 1u : 0u;
    d->hmpre = (uint32_t)d->scratch_va[272] |
               ((uint32_t)d->scratch_va[273] << 8) |
               ((uint32_t)d->scratch_va[274] << 16) |
               ((uint32_t)d->scratch_va[275] << 24);
    d->dsm_supported = (d->scratch_va[520] & 0x04u) ? 1u : 0u;
    d->vwc_present = (d->scratch_va[525] & 1u) ? 1u : 0u;
    {
        uint8_t mdts = d->scratch_va[77];
        uint32_t prp_cap = (d->prp_list_max ? d->prp_list_max : NVME_PRP_LIST_MAX) * NVME_PAGE_SIZE;
        if (prp_cap > 2097152u) {
            prp_cap = 2097152u; /* Single 4 KiB PRP list page covers up to 2 MiB */
        }
        if (mdts > 0u && (mdts + 12u + mpsmin) < 28u) {
            uint32_t mdts_bytes = 1u << (12u + mpsmin + mdts);
            d->max_xfer_bytes = (mdts_bytes < prp_cap) ? mdts_bytes : prp_cap;
        } else {
            d->max_xfer_bytes = prp_cap;
        }
    }
    nn = (uint32_t)d->scratch_va[516] |
         ((uint32_t)d->scratch_va[517] << 8) |
         ((uint32_t)d->scratch_va[518] << 16) |
         ((uint32_t)d->scratch_va[519] << 24);
    if (nn == 0u) nn = 1u;
    if (nn > 64u) nn = 64u;

    /* 5. Identify first active non-metadata Namespace (CNS = 0) */
    d->nsid = 0u;
    d->total_blocks = 0u;
    for (nsid = 1u; nsid <= nn; nsid++) {
        uint64_t nsze;
        uint8_t nlbaf, raw_flbas, flbas, lbads;
        uint16_t ms;
        uint32_t lbaf_off;
        memset(d->scratch_va, 0, NVME_PAGE_SIZE);
        memset(&cmd, 0, sizeof(cmd));
        cmd.opcode = NVME_ADMIN_IDENTIFY;
        cmd.nsid = nsid;
        cmd.prp1 = d->scratch_phys;
        cmd.cdw10 = 0u; /* CNS = 0: Identify Namespace */
        if (nv_submit_admin_sync(d, &cmd, NULL) != NVME_OK) {
            continue;
        }
        nsze = (uint64_t)d->scratch_va[0] |
               ((uint64_t)d->scratch_va[1] << 8) |
               ((uint64_t)d->scratch_va[2] << 16) |
               ((uint64_t)d->scratch_va[3] << 24) |
               ((uint64_t)d->scratch_va[4] << 32) |
               ((uint64_t)d->scratch_va[5] << 40) |
               ((uint64_t)d->scratch_va[6] << 48) |
               ((uint64_t)d->scratch_va[7] << 56);
        if (nsze == 0u) continue;
        nlbaf = d->scratch_va[25];
        raw_flbas = d->scratch_va[26];
        /* NVMe 1.4/2.0 nvme_lbaf_index(): bits [3:0] | (bits [6:5] << 4) -> 0..63 */
        flbas = (uint8_t)((raw_flbas & 0x0Fu) | ((raw_flbas & 0x60u) >> 1));
        if (flbas > nlbaf && flbas >= 16u) {
            flbas = (uint8_t)(raw_flbas & 0x0Fu);
        }
        lbaf_off = 128u + (uint32_t)flbas * 4u;
        ms = (uint16_t)d->scratch_va[lbaf_off] | ((uint16_t)d->scratch_va[lbaf_off + 1u] << 8);
        if (ms != 0u) {
            /* Skip DIF/inline-metadata namespaces unsuitable for standard 512/4K block DMA */
            continue;
        }
        lbads = d->scratch_va[lbaf_off + 2u];
        if (lbads < 9u || lbads > 12u) continue;
        d->nsid = nsid;
        d->total_blocks = nsze;
        d->lba_shift = lbads;
        d->block_size = 1u << lbads;
        break;
    }
    if (d->nsid == 0u || d->total_blocks == 0u) {
        osal_log("nvme: no active namespace found\n");
        return NVME_ERR_NOT_READY;
    }

    /* 6. Force Power State 0 (maximum performance) and disable APST idle throttling */
    if (d->npss > 0u) {
        memset(&cmd, 0, sizeof(cmd));
        cmd.opcode = NVME_ADMIN_SET_FEATURES;
        cmd.cdw10 = NVME_FEAT_POWER_MGMT;
        cmd.cdw11 = 0u; /* PS = 0, WH = 0 */
        (void)nv_submit_admin_sync(d, &cmd, NULL);
    }

    if (d->apsta) {
        memset(d->scratch_va, 0, 256u);
        memset(&cmd, 0, sizeof(cmd));
        cmd.opcode = NVME_ADMIN_SET_FEATURES;
        cmd.prp1 = d->scratch_phys;
        cmd.cdw10 = NVME_FEAT_AUTO_PST;
        cmd.cdw11 = 0u; /* APSTE = 0 */
        (void)nv_submit_admin_sync(d, &cmd, NULL);
    }

    if (d->npss > 0u) {
        uint32_t ps_res = 0xFFu;
        memset(&cmd, 0, sizeof(cmd));
        cmd.opcode = NVME_ADMIN_GET_FEATURES;
        cmd.cdw10 = NVME_FEAT_POWER_MGMT;
        if (nv_submit_admin_sync(d, &cmd, &ps_res) == NVME_OK) {
            d->power_state = (uint8_t)(ps_res & 0x1Fu);
        } else {
            d->power_state = 0u;
        }
    } else {
        d->power_state = 0u;
    }

    /* 6a. Enable Volatile Write Cache if present (FID = 0x06, WCE = 1) */
    if (d->vwc_present) {
        memset(&cmd, 0, sizeof(cmd));
        cmd.opcode = NVME_ADMIN_SET_FEATURES;
        cmd.cdw10 = NVME_FEAT_VOLATILE_WC;
        cmd.cdw11 = 1u; /* WCE = 1 */
        if (nv_submit_admin_sync(d, &cmd, NULL) != NVME_OK) {
            d->vwc_present = 0u;
        }
    }

    /* 6b. Set Number of Queues (FID = 0x07 -> 1 SQ, 1 CQ) */
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_SET_FEATURES;
    cmd.cdw10 = NVME_FEAT_NUM_QUEUES;
    cmd.cdw11 = 0x00000000u; /* 0 = 1 SQ, 1 CQ */
    (void)nv_submit_admin_sync(d, &cmd, NULL);

    /* 7. Create I/O CQ #1 (PC=1, IEN=enable_irq, IV=0) */
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_CREATE_CQ;
    cmd.prp1 = d->iocq_phys;
    cmd.cdw10 = (((uint32_t)(d->io_depth - 1u)) << 16) | 1u; /* QID=1 */
    cmd.cdw11 = 1u | (enable_irq ? 2u : 0u);                 /* PC=1, IEN */
    rc = nv_submit_admin_sync(d, &cmd, NULL);
    if (rc != NVME_OK) return rc;

    /* 8. Create I/O SQ #1 (PC=1, QPRIO=Medium [Intel 600p/SM2260 quirk], CQID=1) */
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_CREATE_SQ;
    cmd.prp1 = d->iosq_phys;
    cmd.cdw10 = (((uint32_t)(d->io_depth - 1u)) << 16) | 1u; /* QID=1 */
    cmd.cdw11 = (1u << 16) | (2u << 1) | 1u;                 /* CQID=1, QPRIO=MEDIUM, PC=1 */
    rc = nv_submit_admin_sync(d, &cmd, NULL);
    if (rc != NVME_OK) return rc;

    if (enable_irq) {
        nv_w32(d, NVME_REG_INTMC, 1u);
    }

    d->ready = 1u;
    osal_log("nvme: init ok: v%u.%u model='%s' nsid=%u blk=%u blocks=%u max_xfer=%u\n",
             d->version >> 16, (d->version >> 8) & 0xFFu, d->model, d->nsid,
             d->block_size, (uint32_t)d->total_blocks, d->max_xfer_bytes);
    return NVME_OK;
}

void nvme_shutdown(nvme_dev_t *d) {
    uint32_t cc, csts, i;
    if (!d) return;
    if (d->mmio && d->ready) {
        nv_w32(d, NVME_REG_INTMS, 0xFFFFFFFFu);
        cc = nv_r32(d, NVME_REG_CC);
        csts = nv_r32(d, NVME_REG_CSTS);
        if (cc != 0xFFFFFFFFu && (cc & NVME_CC_ENABLE)) {
            /* Delete I/O SQ1 and CQ1 before CC.SHN_NORMAL per NVMe 1.4 Sec 7.6.2
             * & Linux nvme_dev_disable (required by SM2260/Intel 600p firmware). */
            if (csts != 0xFFFFFFFFu && (csts & NVME_CSTS_RDY) && !(csts & NVME_CSTS_CFS) &&
                d->asq && d->acq && d->admin_depth >= 2u) {
                nvme_sqe_t cmd;
                memset(&cmd, 0, sizeof(cmd));
                cmd.opcode = NVME_ADMIN_DELETE_SQ;
                cmd.cdw10  = 1u; /* QID = 1 */
                (void)nv_submit_admin_sync(d, &cmd, NULL);
                memset(&cmd, 0, sizeof(cmd));
                cmd.opcode = NVME_ADMIN_DELETE_CQ;
                cmd.cdw10  = 1u; /* QID = 1 */
                (void)nv_submit_admin_sync(d, &cmd, NULL);
            }
            nv_w32(d, NVME_REG_CC, (cc & ~NVME_CC_SHN_MASK) | NVME_CC_SHN_NORMAL);
            for (i = 0u; i < 2000u; i++) {
                if ((nv_r32(d, NVME_REG_CSTS) & NVME_CSTS_SHST_MASK) == NVME_CSTS_SHST_CMPLT) {
                    break;
                }
                osal_mdelay(1u);
            }
        }
    }
    if (d->dma_owned && d->dma_va) {
        osal_dma_free(d->dma_va, NVME_DMA_BYTES);
        d->dma_va = NULL;
        d->dma_phys = 0u;
        d->dma_owned = 0u;
    }
    d->ready = 0u;
    d->async_active = 0u;
    d->cq_dirty = 0u;
}

int nvme_get_smart_info(nvme_dev_t *d, nvme_smart_info_t *out) {
    nvme_sqe_t cmd;
    uint64_t duw_lo;
    int rc;

    if (!out) return NVME_ERR_PARAM;
    memset(out, 0, sizeof(*out));
    if (!d || !d->ready || !d->scratch_va || d->scratch_phys == 0u) {
        return NVME_ERR_NOT_READY;
    }

    memset(d->scratch_va, 0, 512u);
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_ADMIN_GET_LOG_PAGE;
    cmd.nsid   = 0xFFFFFFFFu; /* Global controller SMART/Health log */
    cmd.prp1   = d->scratch_phys;
    cmd.cdw10  = (127u << 16) | NVME_LOG_SMART; /* 128 DWORDs (512 B), 0-based NUMD=127 */

    rc = nv_submit_admin_sync(d, &cmd, NULL);
    if (rc != NVME_OK) {
        return rc;
    }

    out->critical_warning = d->scratch_va[0];
    out->temp_kelvin      = (uint16_t)d->scratch_va[1] | ((uint16_t)d->scratch_va[2] << 8);
    out->avail_spare      = d->scratch_va[3];
    out->percent_used     = d->scratch_va[5];
    duw_lo = (uint64_t)d->scratch_va[48] |
             ((uint64_t)d->scratch_va[49] << 8) |
             ((uint64_t)d->scratch_va[50] << 16) |
             ((uint64_t)d->scratch_va[51] << 24) |
             ((uint64_t)d->scratch_va[52] << 32) |
             ((uint64_t)d->scratch_va[53] << 40) |
             ((uint64_t)d->scratch_va[54] << 48) |
             ((uint64_t)d->scratch_va[55] << 56);
    /* 1 data unit = 1000 x 512 B = 512,000 B (125 / 262,144 GiB = 125 >> 18) */
    out->data_written_gib = (uint32_t)(((duw_lo >> 7) * 125ULL) >> 11);
    out->valid = 1u;
    return NVME_OK;
}

int nvme_submit_io_slot_ex(nvme_dev_t *d, uint16_t slot, int is_write,
                           uint64_t lba, uint32_t blocks,
                           const nvme_sg_entry_t *sg, uint32_t sg_count,
                           int ring_db)
{
    nvme_sqe_t sqe;
    uint64_t prp1 = 0u, prp2 = 0u;
    uint32_t total_bytes;
    uint64_t *slot_prp_va;
    uint64_t  slot_prp_phys;
    int rc;

    if (!d || !d->ready) return NVME_ERR_NOT_READY;
    if (slot >= NVME_MAX_SLOTS || blocks == 0u || blocks > 65536u) return NVME_ERR_PARAM;
    if (lba >= d->total_blocks || (uint64_t)blocks > d->total_blocks - lba) {
        return NVME_ERR_PARAM;
    }

    total_bytes = blocks << d->lba_shift;
    if (d->max_xfer_bytes > 0u && total_bytes > d->max_xfer_bytes) {
        return NVME_ERR_UNALIGNED; /* Signal miniport to split via chunked path */
    }

    /* Slots 0..15 reside in page 5 (prp_list_va); slots 16..31 reside in page 6 (prp_list2_va) */
    if (slot < 16u) {
        slot_prp_va   = d->prp_list_va   + (size_t)slot * NVME_SLOT_PRP_ENTRIES;
        slot_prp_phys = d->prp_list_phys + (uint64_t)slot * (NVME_SLOT_PRP_ENTRIES * sizeof(uint64_t));
    } else if (d->prp_list2_va != NULL && d->prp_list2_phys != 0u) {
        uint16_t s2 = (uint16_t)(slot - 16u);
        slot_prp_va   = d->prp_list2_va   + (size_t)s2 * NVME_SLOT_PRP_ENTRIES;
        slot_prp_phys = d->prp_list2_phys + (uint64_t)s2 * (NVME_SLOT_PRP_ENTRIES * sizeof(uint64_t));
    } else {
        return NVME_ERR_NOMEM;
    }

    rc = nv_build_prps_slice(slot_prp_va, slot_prp_phys, NVME_SLOT_PRP_ENTRIES,
                             sg, sg_count, total_bytes, &prp1, &prp2);
    if (rc != NVME_OK) return rc;

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = is_write ? NVME_CMD_WRITE : NVME_CMD_READ;
    sqe.cid    = (uint16_t)(slot + 1u);
    sqe.nsid   = d->nsid;
    sqe.prp1   = prp1;
    sqe.prp2   = prp2;
    sqe.cdw10  = (uint32_t)(lba & 0xFFFFFFFFu);
    sqe.cdw11  = (uint32_t)(lba >> 32);
    sqe.cdw12  = blocks - 1u; /* NLB is 0-based */

    d->iosq[d->iosq_tail] = sqe;
    d->iosq_tail = (uint16_t)((d->iosq_tail + 1u) % d->io_depth);
    if (ring_db) {
        nv_ring_sq_db(d, 1u, d->iosq_tail);
    }
    return NVME_OK;
}

int nvme_submit_io_slot(nvme_dev_t *d, uint16_t slot, int is_write,
                        uint64_t lba, uint32_t blocks,
                        const nvme_sg_entry_t *sg, uint32_t sg_count)
{
    return nvme_submit_io_slot_ex(d, slot, is_write, lba, blocks, sg, sg_count, 1);
}

void nvme_ring_iosq_doorbell(nvme_dev_t *d) {
    if (d && d->ready && d->mmio) {
        nv_ring_sq_db(d, 1u, d->iosq_tail);
    }
}

int nvme_submit_flush_slot(nvme_dev_t *d, uint16_t slot) {
    nvme_sqe_t sqe;

    if (!d || !d->ready) return NVME_ERR_NOT_READY;
    if (slot >= NVME_MAX_SLOTS) return NVME_ERR_PARAM;

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_CMD_FLUSH;
    sqe.cid    = (uint16_t)(slot + 1u);
    sqe.nsid   = d->nsid;

    d->iosq[d->iosq_tail] = sqe;
    d->iosq_tail = (uint16_t)((d->iosq_tail + 1u) % d->io_depth);
    nv_ring_sq_db(d, 1u, d->iosq_tail);
    return NVME_OK;
}

int nvme_poll_cqe(nvme_dev_t *d, uint16_t *slot_out, int *status_out) {
    volatile nvme_cqe_t *cqe;
    uint16_t status, got_cid, sc;

    if (!d || !d->ready || !d->iocq) return 0;

    cqe = &d->iocq[d->iocq_head];
    /* Avoid LOCK-prefixed memory barrier on failed spin polls so CPU polling
     * does not contend on the memory bus while NVMe PCIe DMA is streaming. */
    status = cqe->status;
    if ((status & 1u) != d->iocq_phase) {
        return 0;
    }
    osal_mb(); /* ensure cid read strictly after phase bit observed */

    got_cid = cqe->cid;
    sc = (uint16_t)(status >> 1);
    d->last_status = sc;

    d->iocq_head = (uint16_t)(d->iocq_head + 1u);
    if (d->iocq_head >= d->io_depth) {
        d->iocq_head = 0u;
        d->iocq_phase ^= 1u;
    }
    d->cq_dirty = 1u;

    if (slot_out) {
        *slot_out = (got_cid > 0u && got_cid <= NVME_MAX_SLOTS)
                    ? (uint16_t)(got_cid - 1u) : 0xFFFFu;
    }
    if (status_out) {
        *status_out = (sc == 0u) ? NVME_OK : NVME_ERR_IO;
    }
    return 1;
}

void nvme_commit_cq(nvme_dev_t *d) {
    if (d && d->cq_dirty && d->mmio) {
        d->cq_dirty = 0u;
        nv_ring_cq_db(d, 1u, d->iocq_head);
    }
}

int nvme_start_io_sg(nvme_dev_t *d, int is_write, uint64_t lba, uint32_t blocks,
                     const nvme_sg_entry_t *sg, uint32_t sg_count)
{
    nvme_sqe_t sqe;
    uint64_t prp1 = 0u, prp2 = 0u;
    uint32_t total_bytes;
    uint16_t cid;
    int rc;

    if (!d || !d->ready) return NVME_ERR_NOT_READY;
    if (d->async_active) return NVME_ERR_BUSY;
    if (blocks == 0u || blocks > 65536u) return NVME_ERR_PARAM;
    if (lba >= d->total_blocks || (uint64_t)blocks > d->total_blocks - lba) {
        return NVME_ERR_PARAM;
    }

    total_bytes = blocks << d->lba_shift;
    if (d->max_xfer_bytes > 0u && total_bytes > d->max_xfer_bytes) {
        return NVME_ERR_UNALIGNED;
    }
    rc = nv_build_prps_slice(d->prp_list_va, d->prp_list_phys,
                             d->prp_list_max ? d->prp_list_max : NVME_PRP_LIST_MAX,
                             sg, sg_count, total_bytes, &prp1, &prp2);
    if (rc != NVME_OK) return rc;

    /* Reserve 0x8001..0xFFFF for sync/legacy commands so they never collide with slot CIDs 1..32 */
    cid = (uint16_t)(0x8000u | ((++d->next_cid) & 0x7FFFu));
    if (cid == 0x8000u) cid = 0x8001u;

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = is_write ? NVME_CMD_WRITE : NVME_CMD_READ;
    sqe.cid    = cid;
    sqe.nsid   = d->nsid;
    sqe.prp1   = prp1;
    sqe.prp2   = prp2;
    sqe.cdw10  = (uint32_t)(lba & 0xFFFFFFFFu);
    sqe.cdw11  = (uint32_t)(lba >> 32);
    sqe.cdw12  = blocks - 1u; /* NLB is 0-based */

    d->async_active = 1u;
    d->async_cid = cid;
    d->iosq[d->iosq_tail] = sqe;
    d->iosq_tail = (uint16_t)((d->iosq_tail + 1u) % d->io_depth);
    nv_ring_sq_db(d, 1u, d->iosq_tail);
    return NVME_OK;
}

int nvme_start_flush(nvme_dev_t *d) {
    nvme_sqe_t sqe;
    uint16_t cid;

    if (!d || !d->ready) return NVME_ERR_NOT_READY;
    if (d->async_active) return NVME_ERR_BUSY;

    cid = (uint16_t)(0x8000u | ((++d->next_cid) & 0x7FFFu));
    if (cid == 0x8000u) cid = 0x8001u;

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_CMD_FLUSH;
    sqe.cid    = cid;
    sqe.nsid   = d->nsid;

    d->async_active = 1u;
    d->async_cid = cid;
    d->iosq[d->iosq_tail] = sqe;
    d->iosq_tail = (uint16_t)((d->iosq_tail + 1u) % d->io_depth);
    nv_ring_sq_db(d, 1u, d->iosq_tail);
    return NVME_OK;
}

int nvme_handle_irq(nvme_dev_t *d, int *completed_out, int *status_out) {
    int serviced = 0;

    if (completed_out) *completed_out = 0;
    if (status_out) *status_out = NVME_OK;
    if (!d || !d->ready || !d->iocq) return 0;

    for (;;) {
        volatile nvme_cqe_t *cqe = &d->iocq[d->iocq_head];
        uint16_t status;
        uint16_t got_cid;
        uint16_t sc;

        status = cqe->status;
        if ((status & 1u) != d->iocq_phase) {
            break;
        }
        osal_mb(); /* ensure cid read strictly after phase bit observed */
        serviced = 1;
        got_cid = cqe->cid;
        sc = (uint16_t)(status >> 1);

        d->iocq_head = (uint16_t)(d->iocq_head + 1u);
        if (d->iocq_head >= d->io_depth) {
            d->iocq_head = 0u;
            d->iocq_phase ^= 1u;
        }
        d->cq_dirty = 1u;

        if (d->async_active && got_cid == d->async_cid) {
            d->async_active = 0u;
            d->last_status = sc;
            if (completed_out) *completed_out = 1;
            if (status_out) *status_out = (sc == 0u) ? NVME_OK : NVME_ERR_IO;
        }
    }
    nvme_commit_cq(d);
    return serviced;
}

static int nv_poll_async_sync(nvme_dev_t *d) {
    uint32_t iter;
    /* Lock-free L1 WB cache spin with PAUSE for the first 2,097,152 checks
     * (~15 ms on 2-3 GHz x86) so normal sequential and random NVMe reads/writes
     * never drop into legacy LPC/ISA port-I/O ScsiPortStallExecution(10us)
     * stalls while PCIe Bus-Master DMA is streaming into DRAM, then 10 us
     * intervals up to 5 seconds. */
    for (iter = 0u; iter < 2597152u; iter++) {
        if (!d->async_active) {
            return (d->last_status == 0u) ? NVME_OK : NVME_ERR_IO;
        }
        if (d->iocq && ((d->iocq[d->iocq_head].status & 1u) == d->iocq_phase)) {
            int done = 0, st = NVME_OK;
            (void)nvme_handle_irq(d, &done, &st);
            if (done) return st;
            if (!d->async_active) {
                return (d->last_status == 0u) ? NVME_OK : NVME_ERR_IO;
            }
        }
        if (iter < 2097152u) {
            osal_cpu_pause();
        } else {
            osal_udelay(10u);
        }
    }
    d->async_active = 0u;
    return NVME_ERR_TIMEOUT;
}

int nvme_rw_sg_sync(nvme_dev_t *d, int is_write, uint64_t lba, uint32_t blocks,
                    const nvme_sg_entry_t *sg, uint32_t sg_count)
{
    int rc = nvme_start_io_sg(d, is_write, lba, blocks, sg, sg_count);
    if (rc != NVME_OK) return rc;
    return nv_poll_async_sync(d);
}

int nvme_rw_sync(nvme_dev_t *d, int is_write, uint64_t lba, uint32_t blocks, void *buf) {
    nvme_sg_entry_t sg[132];
    uint32_t sg_count = 0u;
    uint8_t *p = (uint8_t *)buf;
    uint32_t rem;

    if (!d || !d->ready || !buf || blocks == 0u) return NVME_ERR_PARAM;
    rem = blocks << d->lba_shift;
    while (rem > 0u) {
        uintptr_t va = (uintptr_t)p;
        uint32_t off = (uint32_t)(va & NVME_PAGE_MASK);
        uint32_t chunk = NVME_PAGE_SIZE - off;
        if (chunk > rem) chunk = rem;
        if (sg_count >= 132u) return NVME_ERR_NOMEM;
        sg[sg_count].phys_addr = osal_virt_to_phys(p);
        sg[sg_count].len = chunk;
        sg_count++;
        p += chunk;
        rem -= chunk;
    }
    return nvme_rw_sg_sync(d, is_write, lba, blocks, sg, sg_count);
}

int nvme_flush_sync(nvme_dev_t *d) {
    int rc;
    if (!d || !d->ready) return NVME_ERR_NOT_READY;
    rc = nvme_start_flush(d);
    if (rc != NVME_OK) return rc;
    return nv_poll_async_sync(d);
}

int nvme_deallocate_ranges_sync(nvme_dev_t *d, const nvme_dsm_range_t *ranges, uint32_t count) {
    nvme_sqe_t sqe;
    uint16_t cid;
    uint32_t i;

    if (!d || !d->ready) return NVME_ERR_NOT_READY;
    if (!d->dsm_supported || !d->scratch_va || d->scratch_phys == 0u) {
        return NVME_ERR_NOT_READY;
    }
    if (d->async_active) return NVME_ERR_BUSY;
    if (!ranges || count == 0u || count > NVME_DSM_MAX_RANGES) {
        return NVME_ERR_PARAM;
    }

    for (i = 0u; i < count; i++) {
        uint8_t *rng = d->scratch_va + i * 16u;
        uint32_t cattr = ranges[i].cattr;
        uint32_t blocks = ranges[i].nlb;
        uint64_t lba = ranges[i].slba;

        if (blocks == 0u || lba >= d->total_blocks ||
            (uint64_t)blocks > d->total_blocks - lba) {
            return NVME_ERR_PARAM;
        }
        rng[0]  = (uint8_t)(cattr & 0xFFu);
        rng[1]  = (uint8_t)((cattr >> 8) & 0xFFu);
        rng[2]  = (uint8_t)((cattr >> 16) & 0xFFu);
        rng[3]  = (uint8_t)((cattr >> 24) & 0xFFu);
        rng[4]  = (uint8_t)(blocks & 0xFFu);
        rng[5]  = (uint8_t)((blocks >> 8) & 0xFFu);
        rng[6]  = (uint8_t)((blocks >> 16) & 0xFFu);
        rng[7]  = (uint8_t)((blocks >> 24) & 0xFFu);
        rng[8]  = (uint8_t)(lba & 0xFFu);
        rng[9]  = (uint8_t)((lba >> 8) & 0xFFu);
        rng[10] = (uint8_t)((lba >> 16) & 0xFFu);
        rng[11] = (uint8_t)((lba >> 24) & 0xFFu);
        rng[12] = (uint8_t)((lba >> 32) & 0xFFu);
        rng[13] = (uint8_t)((lba >> 40) & 0xFFu);
        rng[14] = (uint8_t)((lba >> 48) & 0xFFu);
        rng[15] = (uint8_t)((lba >> 56) & 0xFFu);
    }
    osal_mb();

    cid = (uint16_t)(0x8000u | ((++d->next_cid) & 0x7FFFu));
    if (cid == 0x8000u) cid = 0x8001u;

    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = NVME_CMD_DSM;
    sqe.cid    = cid;
    sqe.nsid   = d->nsid;
    sqe.prp1   = d->scratch_phys;
    sqe.cdw10  = count - 1u;     /* NR is 0-based (0..255 -> 1..256 ranges) */
    sqe.cdw11  = NVME_DSMGMT_AD; /* Attribute: Deallocate (TRIM) */

    d->async_active = 1u;
    d->async_cid = cid;
    d->iosq[d->iosq_tail] = sqe;
    d->iosq_tail = (uint16_t)((d->iosq_tail + 1u) % d->io_depth);
    nv_ring_sq_db(d, 1u, d->iosq_tail);
    return nv_poll_async_sync(d);
}

int nvme_deallocate_sync(nvme_dev_t *d, uint64_t lba, uint32_t blocks) {
    nvme_dsm_range_t one;
    one.cattr = 0u;
    one.nlb   = blocks;
    one.slba  = lba;
    return nvme_deallocate_ranges_sync(d, &one, 1u);
}
