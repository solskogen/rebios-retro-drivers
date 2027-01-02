/*
 * nvme_core.h - Portable NVMe 1.0-1.4 Host Controller Core
 *
 * Ported from Linux v6.12 drivers/nvme/host/pci.c & NVM Express Base Spec 1.4.
 * Target environments:
 *   - Bare-metal i386 QEMU test harness (tests/qemu/test_nvme.c)
 *   - Windows 98 / 98SE / Win2k / XP / XP x64 ScsiPort miniport (drivers/storage_nvme/nvme98.c)
 *
 * Rules: no OS headers, no locking, no floating point, no 64-bit division.
 */
#ifndef HWCORE_NVME_CORE_H
#define HWCORE_NVME_CORE_H

#include "osal.h"
#include <stdint.h>
#include <stddef.h>

/* ---- NVMe BAR0 MMIO Registers ------------------------------------------- */
#define NVME_REG_CAP_LO         0x0000u
#define NVME_REG_CAP_HI         0x0004u
#define NVME_REG_VS             0x0008u
#define NVME_REG_INTMS          0x000Cu
#define NVME_REG_INTMC          0x0010u
#define NVME_REG_CC             0x0014u
#define NVME_REG_CSTS           0x001Cu
#define NVME_REG_AQA            0x0024u
#define NVME_REG_ASQ_LO         0x0028u
#define NVME_REG_ASQ_HI         0x002Cu
#define NVME_REG_ACQ_LO         0x0030u
#define NVME_REG_ACQ_HI         0x0034u
#define NVME_REG_DBS            0x1000u

/* CAP.CSS bits (CAP_HI bits [12:5]) */
#define NVME_CAP_CSS_NVM        (1u << 0)
#define NVME_CAP_CSS_CSI        (1u << 6)

/* CC bits */
#define NVME_CC_ENABLE          (1u << 0)
#define NVME_CC_CSS_NVM         (0u << 4)
#define NVME_CC_CSS_CSI         (6u << 4)
#define NVME_CC_MPS_4K          (0u << 7)
#define NVME_CC_AMS_RR          (0u << 11)
#define NVME_CC_SHN_NONE        (0u << 14)
#define NVME_CC_SHN_NORMAL      (1u << 14)
#define NVME_CC_SHN_MASK        (3u << 14)
#define NVME_CC_IOSQES          (6u << 16) /* 64 bytes */
#define NVME_CC_IOCQES          (4u << 20) /* 16 bytes */

/* CSTS bits */
#define NVME_CSTS_RDY           (1u << 0)
#define NVME_CSTS_CFS           (1u << 1)
#define NVME_CSTS_SHST_MASK     (3u << 2)
#define NVME_CSTS_SHST_CMPLT    (2u << 2)

/* Admin opcodes & Feature IDs */
#define NVME_ADMIN_DELETE_SQ    0x00u
#define NVME_ADMIN_CREATE_SQ    0x01u
#define NVME_ADMIN_GET_LOG_PAGE 0x02u
#define NVME_ADMIN_DELETE_CQ    0x04u
#define NVME_ADMIN_CREATE_CQ    0x05u
#define NVME_ADMIN_IDENTIFY     0x06u
#define NVME_ADMIN_SET_FEATURES 0x09u
#define NVME_ADMIN_GET_FEATURES 0x0Au

#define NVME_LOG_SMART          0x02u

#define NVME_FEAT_POWER_MGMT    0x02u
#define NVME_FEAT_VOLATILE_WC   0x06u
#define NVME_FEAT_NUM_QUEUES    0x07u
#define NVME_FEAT_AUTO_PST      0x0Cu

/* NVM I/O opcodes */
#define NVME_CMD_FLUSH          0x00u
#define NVME_CMD_WRITE          0x01u
#define NVME_CMD_READ           0x02u
#define NVME_CMD_DSM            0x09u

/* Dataset Management (TRIM / Deallocate) attributes & range descriptor */
#define NVME_DSMGMT_AD          (1u << 2)
#define NVME_DSM_MAX_RANGES     256u   /* 256 x 16B = 4096B (fits 1 scratch page) */

typedef struct nvme_dsm_range {
    uint32_t cattr;
    uint32_t nlb;
    uint64_t slba;
} nvme_dsm_range_t;

/* Geometry & queue constants */
#define NVME_PAGE_SIZE          4096u
#define NVME_PAGE_MASK          0xFFFu
#define NVME_ADMIN_Q_DEPTH      32u
#define NVME_IO_Q_DEPTH         64u
#define NVME_MAX_SLOTS          32u    /* Max concurrent tagged I/O slots (CIDs 1..32) */
#define NVME_SLOT_PRP_ENTRIES   32u    /* 32 x 8B = 256B/slot -> covers >=128 KiB, zero 4K crossings */
#define NVME_PRP_LIST_MAX       512u
#define NVME_DMA_PAGES          7u     /* ASQ, ACQ, IOSQ, IOCQ, Scratch, PRP[0..15], PRP[16..31] */
#define NVME_DMA_BYTES          (NVME_DMA_PAGES * NVME_PAGE_SIZE)

/* Error codes */
#define NVME_OK                 0
#define NVME_ERR_TIMEOUT        (-1)
#define NVME_ERR_IO             (-2)
#define NVME_ERR_PARAM          (-3)
#define NVME_ERR_NOMEM          (-4)
#define NVME_ERR_BUSY           (-5)
#define NVME_ERR_NOT_READY      (-6)
#define NVME_ERR_UNALIGNED      (-7)

typedef struct nvme_sqe {
    uint8_t  opcode;
    uint8_t  flags;
    uint16_t cid;
    uint32_t nsid;
    uint32_t rsvd2;
    uint32_t rsvd3;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} __attribute__((packed)) nvme_sqe_t;

typedef struct nvme_cqe {
    uint32_t result;
    uint32_t rsvd;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status; /* bit 0 = Phase, bits 15:1 = Status Field */
} __attribute__((packed)) nvme_cqe_t;

typedef struct nvme_sg_entry {
    uint64_t phys_addr;
    uint32_t len;
} nvme_sg_entry_t;

typedef struct nvme_dev {
    volatile void *mmio;
    uint32_t       dstrd_bytes;   /* Doorbell stride in bytes (4 << DSTRD) */
    uint32_t       timeout_ms;    /* Controller ready timeout */
    uint32_t       version;
    uint16_t       max_q_entries;
    uint16_t       admin_depth;
    uint16_t       io_depth;

    /* DMA pages: contiguous (dma_va != NULL) or per-page (dma_per_page == 1) */
    uint8_t       *dma_va;
    uint64_t       dma_phys;
    uint8_t        dma_owned;
    uint8_t        dma_per_page;
    uint32_t       prp_list_max;

    nvme_sqe_t    *asq;
    nvme_cqe_t    *acq;
    nvme_sqe_t    *iosq;
    nvme_cqe_t    *iocq;
    uint8_t       *scratch_va;
    uint64_t      *prp_list_va;
    uint64_t      *prp_list2_va;

    uint64_t       asq_phys;
    uint64_t       acq_phys;
    uint64_t       iosq_phys;
    uint64_t       iocq_phys;
    uint64_t       scratch_phys;
    uint64_t       prp_list_phys;
    uint64_t       prp_list2_phys;

    uint16_t       asq_tail;
    uint16_t       acq_head;
    uint8_t        acq_phase;
    uint16_t       iosq_tail;
    uint16_t       iocq_head;
    uint8_t        iocq_phase;
    uint16_t       next_cid;

    /* Namespace 1 geometry & cache/power capabilities */
    uint8_t        ready;
    uint8_t        vwc_present;   /* 1 if Volatile Write Cache present & enabled */
    uint8_t        dsm_supported; /* 1 if Dataset Management (TRIM/Deallocate) supported */
    uint8_t        npss;          /* Number of Power States Support (0-based max PS) */
    uint8_t        apsta;         /* 1 if Autonomous Power State Transitions supported */
    uint8_t        power_state;   /* Active Power State reported by GET_FEATURES(0x02) */
    uint32_t       hmpre;         /* Host Memory Buffer Preferred Size (4 KiB units) */
    uint32_t       nsid;
    uint64_t       total_blocks;
    uint32_t       block_size;
    uint8_t        lba_shift;
    uint32_t       max_xfer_bytes;
    char           model[41];
    char           serial[21];
    char           firmware[9];

    /* Async tracking & completion commit state */
    uint8_t        async_active;
    uint16_t       async_cid;
    uint16_t       last_status;
    uint8_t        cq_dirty;
} nvme_dev_t;

typedef struct nvme_smart_info {
    uint8_t  critical_warning;
    uint8_t  avail_spare;
    uint8_t  percent_used;
    uint8_t  valid;
    uint16_t temp_kelvin;
    uint16_t rsvd;
    uint32_t data_written_gib;
} nvme_smart_info_t;

void nvme_setup(nvme_dev_t *dev, volatile void *mmio);
void nvme_attach_dma(nvme_dev_t *dev, void *va_4k_aligned, uint64_t phys_4k_aligned);
void nvme_attach_dma_pages(nvme_dev_t *dev,
                           void *asq_va, uint64_t asq_pa,
                           void *acq_va, uint64_t acq_pa,
                           void *iosq_va, uint64_t iosq_pa,
                           void *iocq_va, uint64_t iocq_pa,
                           void *scratch_va, uint64_t scratch_pa,
                           void *prp_va, uint64_t prp_pa,
                           uint32_t prp_entries);
void nvme_attach_second_prp_page(nvme_dev_t *dev, void *prp2_va, uint64_t prp2_pa);
int  nvme_init(nvme_dev_t *dev, int enable_irq);
void nvme_shutdown(nvme_dev_t *dev);
int  nvme_get_smart_info(nvme_dev_t *dev, nvme_smart_info_t *out);

/* Multi-slot tagged queuing API (slot 0..NVME_MAX_SLOTS-1, CID = slot + 1) */
int  nvme_submit_io_slot_ex(nvme_dev_t *dev, uint16_t slot, int is_write,
                            uint64_t lba, uint32_t blocks,
                            const nvme_sg_entry_t *sg, uint32_t sg_count,
                            int ring_db);
int  nvme_submit_io_slot(nvme_dev_t *dev, uint16_t slot, int is_write,
                         uint64_t lba, uint32_t blocks,
                         const nvme_sg_entry_t *sg, uint32_t sg_count);
void nvme_ring_iosq_doorbell(nvme_dev_t *dev);
int  nvme_submit_flush_slot(nvme_dev_t *dev, uint16_t slot);
int  nvme_poll_cqe(nvme_dev_t *dev, uint16_t *slot_out, int *status_out);
void nvme_commit_cq(nvme_dev_t *dev);

/* Legacy single-slot async & synchronous API */
int  nvme_start_io_sg(nvme_dev_t *dev, int is_write, uint64_t lba, uint32_t blocks,
                      const nvme_sg_entry_t *sg, uint32_t sg_count);
int  nvme_start_flush(nvme_dev_t *dev);
int  nvme_handle_irq(nvme_dev_t *dev, int *completed_out, int *status_out);

int  nvme_rw_sg_sync(nvme_dev_t *dev, int is_write, uint64_t lba, uint32_t blocks,
                     const nvme_sg_entry_t *sg, uint32_t sg_count);
int  nvme_rw_sync(nvme_dev_t *dev, int is_write, uint64_t lba, uint32_t blocks, void *buf);
int  nvme_flush_sync(nvme_dev_t *dev);
int  nvme_deallocate_ranges_sync(nvme_dev_t *dev, const nvme_dsm_range_t *ranges, uint32_t count);
int  nvme_deallocate_sync(nvme_dev_t *dev, uint64_t lba, uint32_t blocks);

#endif /* HWCORE_NVME_CORE_H */
