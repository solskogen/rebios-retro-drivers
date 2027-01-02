/*
 * test_nvme_core.c - Host ASan/UBSan unit test for common/hwcore/nvme_core.c
 *
 * Models an NVMe 1.4 / 2.0 PCIe controller + Admin/IO SQ/CQ + PRP DMA engine
 * via OSAL_MOCK_MMIO to verify:
 *   1. Two-step CC enable (clearing prior CC.SHN bits while EN=0 before setting EN=1).
 *   2. CAP.MPSMIN > 0 clean rejection and NVMe 2.0 CSI-only CAP.CSS selection.
 *   3. Identify Controller VWC detection + SET_FEATURES(0x06, WCE=1), MDTS unlocking
 *      up to 2 MiB (plus MDTS clamping), and Intel 600p/SM2260 CREATE_SQ QPRIO=MEDIUM.
 *   4. Identify Namespace NVMe 1.4/2.0 6-bit FLBAS index (0..63) and skipping DIF
 *      inline-metadata (ms != 0) namespaces.
 *   5. Full 512 KiB (128-page) and unaligned (+512B, 129-page) PRP1 + PRP2 list DMA.
 *   6. Sync poll resilience when an ISR already consumed the CQE (async_active == 0).
 *   7. Clean nvme_shutdown() (CC.SHN_NORMAL -> CSTS.SHST_CMPLT) + nvme_init() re-init.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#define OSAL_NO_STRING_PROTOS 1
#include "nvme_core.h"

#define MOCK_DMA_BASE  0x20000000ULL
#define MOCK_POOL_SIZE (3u * 1024u * 1024u)
#define MOCK_DISK_SIZE (2u * 1024u * 1024u)

typedef struct mock_nvme_ctrl {
    uint8_t  regs[0x1020];
    uint8_t  disk[MOCK_DISK_SIZE];

    /* Configurable controller capabilities */
    uint8_t  cap_mpsmin;
    uint8_t  cap_css;
    uint8_t  id_mdts;
    uint8_t  id_vwc;
    uint32_t id_nn;
    int      ns1_has_dif_ms;
    int      ns2_4k_flbas18;
    int      simulate_isr_steal_cqe;

    /* Internal queue tracking */
    uint16_t asq_head;
    uint16_t acq_tail;
    uint8_t  acq_phase;
    uint16_t iosq_head;
    uint16_t iocq_tail;
    uint8_t  iocq_phase;
    uint16_t io_q_depth;
    uint64_t iosq_pa;
    uint64_t iocq_pa;

    /* Observed protocol invariants */
    int      shn_hazard_seen;
    int      vwc_enabled;
    int      num_queues_seen;
    uint32_t sq1_qprio;
    uint32_t flush_count;
    uint32_t dsm_count;
    uint64_t last_dsm_slba;
    uint32_t last_dsm_nlb;
    uint32_t last_dsm_nr;
    uint32_t dsm_total_ranges;
    uint32_t delete_sq_count;
    uint32_t delete_cq_count;
    uint32_t shutdown_count;
} mock_nvme_ctrl_t;

static mock_nvme_ctrl_t g_ctrl;
static uint8_t g_dma_pool[MOCK_POOL_SIZE] __attribute__((aligned(4096)));
static size_t  g_dma_bump;

static void dma_pool_reset(void) {
    g_dma_bump = 0u;
    memset(g_dma_pool, 0, sizeof(g_dma_pool));
}

void *osal_dma_alloc(size_t size, size_t align, uint64_t *phys) {
    size_t mask, off;
    if (align < 4096u) align = 4096u;
    mask = align - 1u;
    off = (g_dma_bump + mask) & ~mask;
    if (off + size > sizeof(g_dma_pool)) {
        return NULL;
    }
    g_dma_bump = off + size;
    memset(&g_dma_pool[off], 0, size);
    *phys = MOCK_DMA_BASE + (uint64_t)off;
    return &g_dma_pool[off];
}

void osal_dma_free(void *va, size_t size) {
    (void)va;
    (void)size;
}

void *osal_alloc(size_t size) {
    return calloc(1u, size);
}

void osal_free(void *p) {
    free(p);
}

uint64_t osal_virt_to_phys(const void *va) {
    const uint8_t *p = (const uint8_t *)va;
    if (p < g_dma_pool || p >= g_dma_pool + sizeof(g_dma_pool)) {
        fprintf(stderr, "FATAL: osal_virt_to_phys outside DMA pool\n");
        exit(1);
    }
    return MOCK_DMA_BASE + (uint64_t)(size_t)(p - g_dma_pool);
}

static uint8_t *mock_phys_ptr(uint64_t pa, size_t len) {
    uint64_t off;
    if (pa < MOCK_DMA_BASE) return NULL;
    off = pa - MOCK_DMA_BASE;
    if (off + (uint64_t)len > (uint64_t)sizeof(g_dma_pool)) return NULL;
    return &g_dma_pool[(size_t)off];
}

void osal_udelay(uint32_t us) { (void)us; }
void osal_mdelay(uint32_t ms) { (void)ms; }
void osal_log(const char *fmt, ...) {
    va_list ap;
    (void)fmt;
    va_start(ap, fmt);
    (void)ap;
    va_end(ap);
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr_le64(uint8_t *p, uint64_t v) {
    wr_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

static void mock_post_cqe(uint64_t cq_pa, uint16_t depth, uint16_t *tail, uint8_t *phase,
                          uint16_t sq_id, uint16_t sq_head, uint16_t cid, uint16_t sc)
{
    uint8_t *cq_base = mock_phys_ptr(cq_pa, (size_t)depth * sizeof(nvme_cqe_t));
    nvme_cqe_t cqe;
    if (!cq_base) {
        fprintf(stderr, "FATAL: invalid CQ PA 0x%llx\n", (unsigned long long)cq_pa);
        exit(1);
    }
    memset(&cqe, 0, sizeof(cqe));
    cqe.sq_head = sq_head;
    cqe.sq_id = sq_id;
    cqe.cid = cid;
    cqe.status = (uint16_t)((sc << 1) | (*phase & 1u));
    memcpy(cq_base + (size_t)(*tail) * sizeof(nvme_cqe_t), &cqe, sizeof(cqe));
    *tail = (uint16_t)(*tail + 1u);
    if (*tail >= depth) {
        *tail = 0u;
        *phase ^= 1u;
    }
}

static int mock_prp_dma(mock_nvme_ctrl_t *m, uint64_t prp1, uint64_t prp2,
                        uint32_t disk_off, uint32_t total_bytes, int is_write)
{
    uint32_t first_off, first_chunk, rem, list_idx;

    if (disk_off + total_bytes > sizeof(m->disk)) return -1;
    if ((prp1 & 3u) != 0u) return -1;

    first_off = (uint32_t)(prp1 & NVME_PAGE_MASK);
    first_chunk = NVME_PAGE_SIZE - first_off;
    if (first_chunk > total_bytes) first_chunk = total_bytes;

    {
        uint8_t *p1 = mock_phys_ptr(prp1, first_chunk);
        if (!p1) return -1;
        if (is_write) memcpy(&m->disk[disk_off], p1, first_chunk);
        else          memcpy(p1, &m->disk[disk_off], first_chunk);
    }

    rem = total_bytes - first_chunk;
    disk_off += first_chunk;
    if (rem == 0u) return 0;

    if (rem <= NVME_PAGE_SIZE) {
        uint8_t *p2;
        if ((prp2 & NVME_PAGE_MASK) != 0u) return -1;
        p2 = mock_phys_ptr(prp2, rem);
        if (!p2) return -1;
        if (is_write) memcpy(&m->disk[disk_off], p2, rem);
        else          memcpy(p2, &m->disk[disk_off], rem);
        return 0;
    }

    /* Multi-page PRP list */
    if ((prp2 & 7u) != 0u) return -1;
    list_idx = 0u;
    while (rem > 0u) {
        uint8_t *entry_ptr = mock_phys_ptr(prp2 + (uint64_t)list_idx * 8u, 8u);
        uint64_t page_pa;
        uint32_t chunk = (rem > NVME_PAGE_SIZE) ? NVME_PAGE_SIZE : rem;
        uint8_t *page_ptr;

        if (!entry_ptr) return -1;
        page_pa = rd_le64(entry_ptr);
        if ((page_pa & NVME_PAGE_MASK) != 0u) return -1;
        page_ptr = mock_phys_ptr(page_pa, chunk);
        if (!page_ptr) return -1;
        if (is_write) memcpy(&m->disk[disk_off], page_ptr, chunk);
        else          memcpy(page_ptr, &m->disk[disk_off], chunk);

        disk_off += chunk;
        rem -= chunk;
        list_idx++;
    }
    return 0;
}

static void mock_process_admin_sq(mock_nvme_ctrl_t *m, uint16_t new_tail) {
    uint32_t aqa = rd_le32(&m->regs[NVME_REG_AQA]);
    uint16_t asq_depth = (uint16_t)((aqa & 0xFFFu) + 1u);
    uint16_t acq_depth = (uint16_t)(((aqa >> 16) & 0xFFFu) + 1u);
    uint64_t asq_pa = rd_le64(&m->regs[NVME_REG_ASQ_LO]);
    uint64_t acq_pa = rd_le64(&m->regs[NVME_REG_ACQ_LO]);
    uint8_t *asq_base = mock_phys_ptr(asq_pa, (size_t)asq_depth * sizeof(nvme_sqe_t));

    if (!asq_base) return;

    while (m->asq_head != new_tail) {
        nvme_sqe_t sqe;
        uint16_t sc = 0u;
        memcpy(&sqe, asq_base + (size_t)m->asq_head * sizeof(nvme_sqe_t), sizeof(sqe));
        m->asq_head = (uint16_t)((m->asq_head + 1u) % asq_depth);

        switch (sqe.opcode) {
        case NVME_ADMIN_IDENTIFY: {
            uint8_t *buf = mock_phys_ptr(sqe.prp1, NVME_PAGE_SIZE);
            uint32_t cns = sqe.cdw10 & 0xFFu;
            if (!buf) { sc = 1u; break; }
            memset(buf, 0, NVME_PAGE_SIZE);
            if (cns == 1u) {
                memcpy(buf + 4u,  "SN123456            ", 20u);
                memcpy(buf + 24u, "ReBIOS Mock NVMe SSD                    ", 40u);
                memcpy(buf + 64u, "FW1.4   ", 8u);
                buf[77] = m->id_mdts;
                wr_le32(buf + 272u, 16384u); /* hmpre = 64 MiB (16384 x 4K) */
                wr_le32(buf + 516u, m->id_nn);
                buf[520] = 0x04u; /* ONCS bit 2: DSM (Deallocate/TRIM) supported */
                buf[525] = m->id_vwc;
            } else if (cns == 0u) {
                if (sqe.nsid == 1u) {
                    uint32_t blks = MOCK_DISK_SIZE / 512u;
                    wr_le64(buf + 0u, (uint64_t)blks);
                    buf[25] = 0u; /* nlbaf = 0 */
                    buf[26] = 0u; /* flbas = 0 */
                    wr_le16(buf + 128u, m->ns1_has_dif_ms ? 8u : 0u);
                    buf[130] = 9u; /* 512B */
                } else if (sqe.nsid == 2u && m->ns2_4k_flbas18) {
                    uint32_t blks = MOCK_DISK_SIZE / 4096u;
                    uint32_t off18 = 128u + 18u * 4u;
                    wr_le64(buf + 0u, (uint64_t)blks);
                    buf[25] = 20u; /* nlbaf = 20 (>16 formats, NVMe 1.4/2.0) */
                    /* Encode FLBAS = 18 (0x12): low nibble 0x2 | (high bits 0x1 << 5) = 0x22 */
                    buf[26] = 0x22u;
                    wr_le16(buf + off18, 0u); /* ms = 0 */
                    buf[off18 + 2u] = 12u;    /* lbads = 12 -> 4096B */
                } else {
                    /* Inactive namespace: nsze = 0 */
                }
            } else {
                sc = 1u;
            }
            break;
        }
        case NVME_ADMIN_GET_LOG_PAGE: {
            uint8_t *buf = mock_phys_ptr(sqe.prp1, 512u);
            uint32_t lid = sqe.cdw10 & 0xFFu;
            if (!buf || lid != NVME_LOG_SMART || sqe.nsid != 0xFFFFFFFFu) {
                sc = 1u;
                break;
            }
            memset(buf, 0, 512u);
            buf[0] = 0x04u;          /* critical_warning */
            wr_le16(buf + 1u, 318u); /* 45 C */
            buf[3] = 100u;           /* avail_spare */
            buf[5] = 42u;            /* percent_used */
            wr_le64(buf + 48u, 2097152ULL); /* ~1000 GiB */
            break;
        }
        case NVME_ADMIN_SET_FEATURES: {
            uint32_t fid = sqe.cdw10 & 0xFFu;
            if (fid == NVME_FEAT_VOLATILE_WC) {
                if (m->id_vwc && (sqe.cdw11 & 1u)) m->vwc_enabled = 1;
                else sc = 2u;
            } else if (fid == NVME_FEAT_NUM_QUEUES) {
                m->num_queues_seen = 1;
            }
            break;
        }
        case NVME_ADMIN_DELETE_SQ:
            if ((sqe.cdw10 & 0xFFFFu) == 1u) {
                m->iosq_pa = 0u;
                m->delete_sq_count++;
            } else {
                sc = 1u;
            }
            break;
        case NVME_ADMIN_DELETE_CQ:
            if ((sqe.cdw10 & 0xFFFFu) == 1u && m->iosq_pa == 0u) {
                m->iocq_pa = 0u;
                m->delete_cq_count++;
            } else {
                sc = 1u;
            }
            break;
        case NVME_ADMIN_CREATE_CQ:
            m->iocq_pa = sqe.prp1;
            m->io_q_depth = (uint16_t)(((sqe.cdw10 >> 16) & 0xFFFFu) + 1u);
            m->iocq_tail = 0u;
            m->iocq_phase = 1u;
            break;
        case NVME_ADMIN_CREATE_SQ:
            m->iosq_pa = sqe.prp1;
            m->iosq_head = 0u;
            m->sq1_qprio = (sqe.cdw11 >> 1) & 3u;
            break;
        default:
            sc = 1u;
            break;
        }

        mock_post_cqe(acq_pa, acq_depth, &m->acq_tail, &m->acq_phase,
                      0u, m->asq_head, sqe.cid, sc);
    }
}

static void mock_process_io_sq(mock_nvme_ctrl_t *m, uint16_t new_tail) {
    uint8_t *iosq_base = mock_phys_ptr(m->iosq_pa, (size_t)m->io_q_depth * sizeof(nvme_sqe_t));
    if (!iosq_base) return;

    while (m->iosq_head != new_tail) {
        nvme_sqe_t sqe;
        uint16_t sc = 0u;
        memcpy(&sqe, iosq_base + (size_t)m->iosq_head * sizeof(nvme_sqe_t), sizeof(sqe));
        m->iosq_head = (uint16_t)((m->iosq_head + 1u) % m->io_q_depth);

        if (sqe.opcode == NVME_CMD_FLUSH) {
            m->flush_count++;
        } else if (sqe.opcode == NVME_CMD_DSM) {
            uint32_t nr = (sqe.cdw10 & 0xFFu) + 1u;
            uint8_t *rng = mock_phys_ptr(sqe.prp1, (size_t)nr * 16u);
            if (!rng || (sqe.cdw11 & NVME_DSMGMT_AD) == 0u || (sqe.cdw10 >> 8) != 0u) {
                sc = 2u;
            } else {
                const uint8_t *last_r = rng + (size_t)(nr - 1u) * 16u;
                m->dsm_count++;
                m->last_dsm_nr = nr;
                m->dsm_total_ranges += nr;
                m->last_dsm_nlb = rd_le32(last_r + 4u);
                m->last_dsm_slba = rd_le64(last_r + 8u);
            }
        } else if (sqe.opcode == NVME_CMD_READ || sqe.opcode == NVME_CMD_WRITE) {
            uint64_t lba = (uint64_t)sqe.cdw10 | ((uint64_t)sqe.cdw11 << 32);
            uint32_t blks = (sqe.cdw12 & 0xFFFFu) + 1u;
            uint32_t bsz = (sqe.nsid == 2u && m->ns2_4k_flbas18) ? 4096u : 512u;
            uint32_t bytes = blks * bsz;
            uint32_t off = (uint32_t)lba * bsz;
            if (mock_prp_dma(m, sqe.prp1, sqe.prp2, off, bytes,
                             (sqe.opcode == NVME_CMD_WRITE) ? 1 : 0) != 0) {
                sc = 4u;
            }
        } else {
            sc = 1u;
        }

        mock_post_cqe(m->iocq_pa, m->io_q_depth, &m->iocq_tail, &m->iocq_phase,
                      1u, m->iosq_head, sqe.cid, sc);
    }
}

uint8_t osal_r8(volatile void *b, uint32_t o) {
    const mock_nvme_ctrl_t *m = (const mock_nvme_ctrl_t *)(const void *)b;
    return (o < sizeof(m->regs)) ? m->regs[o] : 0u;
}

uint16_t osal_r16(volatile void *b, uint32_t o) {
    const mock_nvme_ctrl_t *m = (const mock_nvme_ctrl_t *)(const void *)b;
    return (o + 2u <= sizeof(m->regs)) ? (uint16_t)(m->regs[o] | ((uint16_t)m->regs[o + 1u] << 8)) : 0u;
}

uint32_t osal_r32(volatile void *b, uint32_t o) {
    const mock_nvme_ctrl_t *m = (const mock_nvme_ctrl_t *)(const void *)b;
    return (o + 4u <= sizeof(m->regs)) ? rd_le32(&m->regs[o]) : 0u;
}

void osal_w8(volatile void *b, uint32_t o, uint8_t v) {
    mock_nvme_ctrl_t *m = (mock_nvme_ctrl_t *)(void *)b;
    if (o < sizeof(m->regs)) m->regs[o] = v;
}

void osal_w16(volatile void *b, uint32_t o, uint16_t v) {
    mock_nvme_ctrl_t *m = (mock_nvme_ctrl_t *)(void *)b;
    if (o + 2u <= sizeof(m->regs)) wr_le16(&m->regs[o], v);
}

void osal_w32(volatile void *b, uint32_t o, uint32_t v) {
    mock_nvme_ctrl_t *m = (mock_nvme_ctrl_t *)(void *)b;
    if (o + 4u > sizeof(m->regs)) return;

    if (o == NVME_REG_CC) {
        uint32_t old_cc = rd_le32(&m->regs[NVME_REG_CC]);
        uint32_t csts   = rd_le32(&m->regs[NVME_REG_CSTS]);
        uint32_t shn    = v & (3u << 14);

        /* Detect single-step EN=0 -> EN=1 transition while prior CC.SHN was non-zero */
        if (!(old_cc & NVME_CC_ENABLE) && (v & NVME_CC_ENABLE) && ((old_cc & (3u << 14)) != 0u)) {
            m->shn_hazard_seen = 1;
        }

        wr_le32(&m->regs[NVME_REG_CC], v);

        if (!(v & NVME_CC_ENABLE)) {
            csts &= ~(NVME_CSTS_RDY | NVME_CSTS_CFS);
            if (shn == 0u) {
                csts &= ~NVME_CSTS_SHST_MASK;
            }
            wr_le32(&m->regs[NVME_REG_CSTS], csts);
            return;
        }

        /* Controller enabled: check Shutdown Notification first */
        if ((old_cc & NVME_CC_ENABLE) && shn == NVME_CC_SHN_NORMAL) {
            m->shutdown_count++;
            csts = (csts & ~NVME_CSTS_SHST_MASK) | NVME_CSTS_SHST_CMPLT;
            wr_le32(&m->regs[NVME_REG_CSTS], csts);
            return;
        }

        /* Validate selected Command Set against CAP.CSS */
        {
            uint32_t sel_css = v & (7u << 4);
            int css_ok = 0;
            if (sel_css == NVME_CC_CSS_NVM && (m->cap_css & NVME_CAP_CSS_NVM)) css_ok = 1;
            if (sel_css == NVME_CC_CSS_CSI && (m->cap_css & NVME_CAP_CSS_CSI)) css_ok = 1;
            if (!css_ok) {
                wr_le32(&m->regs[NVME_REG_CSTS], NVME_CSTS_CFS);
                return;
            }
        }

        m->asq_head = 0u;
        m->acq_tail = 0u;
        m->acq_phase = 1u;
        wr_le32(&m->regs[NVME_REG_CSTS], NVME_CSTS_RDY);
        return;
    }

    wr_le32(&m->regs[o], v);

    /* Doorbells (DSTRD = 0 -> stride = 4 bytes) */
    if (o == NVME_REG_DBS + 0u) {
        mock_process_admin_sq(m, (uint16_t)(v & 0xFFFFu));
    } else if (o == NVME_REG_DBS + 8u) {
        mock_process_io_sq(m, (uint16_t)(v & 0xFFFFu));
    }
}

static void setup_mock_ctrl(mock_nvme_ctrl_t *m, uint8_t cap_css, uint8_t mpsmin,
                            uint8_t mdts, uint8_t vwc, int pre_shutdown_state)
{
    uint32_t cap_lo, cap_hi;
    memset(m, 0, sizeof(*m));
    m->cap_mpsmin = mpsmin;
    m->cap_css = cap_css;
    m->id_mdts = mdts;
    m->id_vwc = vwc;
    m->id_nn = 1u;

    /* MQES = 63 (64 entries), TO = 10 (5000 ms) */
    cap_lo = 63u | (10u << 24);
    /* DSTRD = 0, CSS = cap_css (bits [12:5]), MPSMIN = mpsmin (bits [19:16]) */
    cap_hi = ((uint32_t)cap_css << 5) | ((uint32_t)mpsmin << 16);

    wr_le32(&m->regs[NVME_REG_CAP_LO], cap_lo);
    wr_le32(&m->regs[NVME_REG_CAP_HI], cap_hi);
    wr_le32(&m->regs[NVME_REG_VS], 0x00010400u); /* NVMe 1.4 */

    if (pre_shutdown_state) {
        /* Simulate warm reboot / prior shutdown leaving CC.SHN_NORMAL set */
        wr_le32(&m->regs[NVME_REG_CC], NVME_CC_ENABLE | NVME_CC_SHN_NORMAL);
        wr_le32(&m->regs[NVME_REG_CSTS], NVME_CSTS_RDY | NVME_CSTS_SHST_CMPLT);
    }
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        exit(1); \
    } \
} while (0)

int main(void) {
    nvme_dev_t dev;
    int rc;

    /* 1. Reject unsupported CAP.MPSMIN > 0 (> 4 KiB minimum page size) cleanly */
    dma_pool_reset();
    setup_mock_ctrl(&g_ctrl, NVME_CAP_CSS_NVM, 1u, 0u, 1u, 0);
    nvme_setup(&dev, &g_ctrl);
    rc = nvme_init(&dev, 1);
    CHECK(rc == NVME_ERR_NOT_READY, "CAP.MPSMIN=1 must return NVME_ERR_NOT_READY");

    /* 2. NVMe 2.0 CSI-only controller (CAP.CSS bit 6 set, bit 0 clear) + prior SHN state */
    dma_pool_reset();
    setup_mock_ctrl(&g_ctrl, NVME_CAP_CSS_CSI, 0u, 0u, 1u, 1);
    nvme_setup(&dev, &g_ctrl);
    rc = nvme_init(&dev, 1);
    CHECK(rc == NVME_OK && dev.ready == 1u, "NVMe 2.0 CSI-only init failed");
    CHECK(!g_ctrl.shn_hazard_seen, "CC.SHN was not cleared while EN=0 before setting EN=1");
    CHECK((rd_le32(&g_ctrl.regs[NVME_REG_CC]) & (7u << 4)) == NVME_CC_CSS_CSI,
          "expected NVME_CC_CSS_CSI selected in CC");
    CHECK(dev.vwc_present == 1u && g_ctrl.vwc_enabled == 1, "expected VWC enabled via SET_FEATURES(0x06)");
    CHECK(g_ctrl.num_queues_seen == 1 && g_ctrl.sq1_qprio == 2u, "expected QPRIO=MEDIUM on SQ1");
    CHECK(dev.max_xfer_bytes == 2097152u, "expected 2 MiB max_xfer_bytes when MDTS=0");
    nvme_shutdown(&dev);
    CHECK(g_ctrl.shutdown_count == 1u, "expected CC.SHN_NORMAL during nvme_shutdown");

    /* 3. MDTS clamping (MDTS=5 -> 128 KiB) + split signal on oversized single transfer */
    dma_pool_reset();
    setup_mock_ctrl(&g_ctrl, NVME_CAP_CSS_NVM, 0u, 5u, 0u, 0);
    nvme_setup(&dev, &g_ctrl);
    rc = nvme_init(&dev, 1);
    CHECK(rc == NVME_OK, "MDTS=5 init failed");
    CHECK(dev.vwc_present == 0u && !g_ctrl.vwc_enabled, "VWC must remain 0 when absent");
    CHECK(dev.max_xfer_bytes == 131072u, "expected MDTS=5 -> 131072 max_xfer_bytes");
    {
        uint64_t pa = 0u;
        void *big = osal_dma_alloc(262144u, 4096u, &pa);
        nvme_sg_entry_t sge;
        CHECK(big != NULL, "256K alloc failed");
        sge.phys_addr = pa;
        sge.len = 262144u;
        rc = nvme_start_io_sg(&dev, 0, 0u, 512u, &sge, 1u);
        CHECK(rc == NVME_ERR_UNALIGNED, "expected NVME_ERR_UNALIGNED when > max_xfer_bytes");
    }
    nvme_shutdown(&dev);

    /* 4. NVMe 1.4/2.0 6-bit FLBAS (index 18 -> 0x22) + skipping DIF metadata (ms != 0) NSID 1 */
    dma_pool_reset();
    setup_mock_ctrl(&g_ctrl, NVME_CAP_CSS_NVM, 0u, 0u, 1u, 0);
    g_ctrl.id_nn = 2u;
    g_ctrl.ns1_has_dif_ms = 1;
    g_ctrl.ns2_4k_flbas18 = 1;
    nvme_setup(&dev, &g_ctrl);
    rc = nvme_init(&dev, 1);
    CHECK(rc == NVME_OK, "6-bit FLBAS + DIF skip init failed");
    CHECK(dev.nsid == 2u && dev.block_size == 4096u && dev.lba_shift == 12u,
          "expected NSID=2 with 4096B block size from FLBAS=18");
    nvme_shutdown(&dev);

    /* 5. Full 512 KiB (128-page) + unaligned (+512B, 129-page) PRP list DMA + shutdown/re-init */
    dma_pool_reset();
    setup_mock_ctrl(&g_ctrl, NVME_CAP_CSS_NVM, 0u, 0u, 1u, 0);
    nvme_setup(&dev, &g_ctrl);
    rc = nvme_init(&dev, 1);
    CHECK(rc == NVME_OK, "512K test init failed");
    {
        uint64_t pa_tx = 0u, pa_rx = 0u;
        uint8_t *tx = (uint8_t *)osal_dma_alloc(524288u + 4096u, 4096u, &pa_tx);
        uint8_t *rx = (uint8_t *)osal_dma_alloc(524288u + 4096u, 4096u, &pa_rx);
        uint32_t i;
        CHECK(tx != NULL && rx != NULL, "512K DMA alloc failed");

        for (i = 0u; i < 524288u; i++) {
            tx[i] = (uint8_t)(((i * 29u) + 0x3Du) ^ (i >> 9));
        }

        /* 5a. Page-aligned 512 KiB (1024 sectors = 128 pages) write + read-back */
        rc = nvme_rw_sync(&dev, 1, 64u, 1024u, tx);
        CHECK(rc == NVME_OK, "512K aligned write failed");
        rc = nvme_rw_sync(&dev, 0, 64u, 1024u, rx);
        CHECK(rc == NVME_OK && memcmp(tx, rx, 524288u) == 0, "512K aligned read-back mismatch");

        /* 5b. Non-page-aligned (+512B offset, 129 pages) 512 KiB write + read-back */
        for (i = 0u; i < 524288u; i++) {
            tx[512u + i] = (uint8_t)(((i * 43u) + 0x71u) ^ (i >> 8));
        }
        memset(rx, 0xAA, 524288u + 4096u);
        rc = nvme_rw_sync(&dev, 1, 1200u, 1024u, tx + 512u);
        CHECK(rc == NVME_OK, "512K +512B unaligned write failed");
        rc = nvme_rw_sync(&dev, 0, 1200u, 1024u, rx + 512u);
        CHECK(rc == NVME_OK && memcmp(tx + 512u, rx + 512u, 524288u) == 0,
              "512K +512B unaligned read-back mismatch");
        CHECK(rx[511] == 0xAAu && rx[512u + 524288u] == 0xAAu,
              "512K +512B guard bytes clobbered");

        /* 6. ISR CQE steal defense: start async flush, let ISR consume CQE first,
         *    then verify sync flush / re-init works cleanly without hanging. */
        rc = nvme_start_flush(&dev);
        CHECK(rc == NVME_OK && dev.async_active == 1u, "nvme_start_flush failed");
        {
            int done = 0, st = -1;
            CHECK(nvme_handle_irq(&dev, &done, &st) == 1 && done == 1 && st == NVME_OK,
                  "ISR nvme_handle_irq failed to consume flush CQE");
            CHECK(dev.async_active == 0u, "async_active not cleared by ISR");
        }
        rc = nvme_flush_sync(&dev);
        CHECK(rc == NVME_OK && g_ctrl.flush_count == 2u, "nvme_flush_sync failed");

        /* 7. Shutdown (deletes I/O SQ1/CQ1, then sets CC.SHN_NORMAL) followed by in-place nvme_init() re-init */
        nvme_shutdown(&dev);
        CHECK(dev.ready == 0u && g_ctrl.shutdown_count == 1u &&
              g_ctrl.delete_sq_count == 1u && g_ctrl.delete_cq_count == 1u,
              "shutdown did not delete I/O queues and complete");
        rc = nvme_init(&dev, 1);
        CHECK(rc == NVME_OK && !g_ctrl.shn_hazard_seen,
              "post-shutdown nvme_init failed or triggered CC.SHN hazard");
        memset(rx, 0, 524288u);
        rc = nvme_rw_sync(&dev, 0, 1200u, 1024u, rx);
        CHECK(rc == NVME_OK && memcmp(tx + 512u, rx, 524288u) == 0,
              "post-shutdown re-init read-back mismatch");

        /* 8. SMART log 0x02, DSM Deallocate (TRIM), and slot >= 16 second PRP page */
        {
            nvme_smart_info_t smart;
            uint16_t doneSlot = 0xFFFFu;
            int slotSt = -1;
            nvme_sg_entry_t sge;

            CHECK(dev.dsm_supported == 1u && dev.hmpre == 16384u,
                  "expected dsm_supported=1 and hmpre=16384");
            rc = nvme_get_smart_info(&dev, &smart);
            CHECK(rc == NVME_OK && smart.valid == 1u && smart.critical_warning == 0x04u &&
                  smart.temp_kelvin == 318u && smart.avail_spare == 100u &&
                  smart.percent_used == 42u && smart.data_written_gib == 1000u,
                  "nvme_get_smart_info mismatch");

            rc = nvme_deallocate_sync(&dev, 2048u, 512u);
            CHECK(rc == NVME_OK && g_ctrl.dsm_count == 1u &&
                  g_ctrl.last_dsm_nr == 1u && g_ctrl.dsm_total_ranges == 1u &&
                  g_ctrl.last_dsm_slba == 2048u && g_ctrl.last_dsm_nlb == 512u,
                  "nvme_deallocate_sync mismatch");

            {
                nvme_dsm_range_t batch[NVME_DSM_MAX_RANGES];
                uint32_t r;
                for (r = 0u; r < NVME_DSM_MAX_RANGES; r++) {
                    batch[r].cattr = 0u;
                    batch[r].nlb   = 4u;
                    batch[r].slba  = 64ULL + (uint64_t)r * 8ULL;
                }
                rc = nvme_deallocate_ranges_sync(&dev, batch, NVME_DSM_MAX_RANGES);
                CHECK(rc == NVME_OK && g_ctrl.dsm_count == 2u &&
                      g_ctrl.last_dsm_nr == NVME_DSM_MAX_RANGES &&
                      g_ctrl.dsm_total_ranges == (1u + NVME_DSM_MAX_RANGES) &&
                      g_ctrl.last_dsm_slba == (64ULL + 255ULL * 8ULL) &&
                      g_ctrl.last_dsm_nlb == 4u,
                      "nvme_deallocate_ranges_sync 256-range batch mismatch");

                /* Out-of-bounds range must be rejected before issuing SQE */
                batch[0].slba = dev.total_blocks;
                batch[0].nlb  = 8u;
                rc = nvme_deallocate_ranges_sync(&dev, batch, 1u);
                CHECK(rc == NVME_ERR_PARAM && g_ctrl.dsm_count == 2u,
                      "nvme_deallocate_ranges_sync failed to reject out-of-bounds range");
            }

            sge.phys_addr = pa_rx;
            sge.len = 4096u;
            rc = nvme_submit_io_slot_ex(&dev, 24u, 0, 64u, 8u, &sge, 1u, 1);
            CHECK(rc == NVME_OK, "slot 24 submit via second PRP page failed");
            CHECK(nvme_poll_cqe(&dev, &doneSlot, &slotSt) == 1 &&
                  doneSlot == 24u && slotSt == NVME_OK,
                  "slot 24 CQE completion mismatch");
            nvme_commit_cq(&dev);
        }
    }
    nvme_shutdown(&dev);

    printf("test_nvme_core: ALL TESTS PASSED\n");
    return 0;
}
