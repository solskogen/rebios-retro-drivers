/*
 * test_nvme.c - Bare-metal QEMU test suite for common/hwcore/nvme_core.c
 */
#include "libk.h"
#include "nvme_core.h"

#define EXPECTED_SECTORS 6291456u /* 3 GiB */
#define HIGH_LBA         5000000u /* > 2 GiB */
#define MAGIC_TAG        0x4E564D45u /* 'EMVN' LE */

static void fill_expected(uint32_t lba, uint8_t *buf) {
    uint32_t i;
    buf[0] = (uint8_t)(MAGIC_TAG & 0xFFu);
    buf[1] = (uint8_t)((MAGIC_TAG >> 8) & 0xFFu);
    buf[2] = (uint8_t)((MAGIC_TAG >> 16) & 0xFFu);
    buf[3] = (uint8_t)((MAGIC_TAG >> 24) & 0xFFu);
    buf[4] = (uint8_t)(lba & 0xFFu);
    buf[5] = (uint8_t)((lba >> 8) & 0xFFu);
    buf[6] = (uint8_t)((lba >> 16) & 0xFFu);
    buf[7] = (uint8_t)((lba >> 24) & 0xFFu);
    for (i = 8u; i < 512u; i++) {
        buf[i] = (uint8_t)(((lba * 41u) ^ (i * 17u) ^ 0x5Au) & 0xFFu);
    }
}

static void verify_prefilled(const uint8_t *buf, uint32_t lba, uint32_t count) {
    uint8_t exp[512];
    uint32_t s;
    for (s = 0u; s < count; s++) {
        fill_expected(lba + s, exp);
        TEST_ASSERT(memcmp(buf + s * 512u, exp, 512u) == 0,
                    "nvme prefilled mismatch at LBA %u", lba + s);
    }
}

void test_main(void) {
    pci_dev_t pci;
    nvme_dev_t dev;
    uint8_t *buf_a, *buf_b;
    uint8_t *sg_pages[6];
    nvme_sg_entry_t sg[6];
    uint64_t phys_tmp;
    int rc;
    uint32_t i;

    /* 1. Discover QEMU NVMe PCIe controller (class 01:08:02) */
    rc = pci_find(0xFFFFu, 0xFFFFu, 0x010802u, 0, &pci);
    TEST_ASSERT(rc == 0, "QEMU NVMe controller not found");
    TEST_ASSERT(pci.bar[0] != 0u && !pci.bar_is_io[0], "invalid NVMe BAR0");
    kprintf("nvme: found PCI %04x:%04x BAR0=0x%llx\n", pci.vendor, pci.device, pci.bar[0]);

    /* 2. Init controller + identify namespace */
    nvme_setup(&dev, (volatile void *)(uintptr_t)pci.bar[0]);
    rc = nvme_init(&dev, 1);
    TEST_ASSERT(rc == NVME_OK, "nvme_init failed: %d", rc);
    TEST_ASSERT(dev.ready == 1u, "nvme not ready");
    TEST_ASSERT(dev.block_size == 512u, "unexpected block size %u", dev.block_size);
    TEST_ASSERT(dev.total_blocks == EXPECTED_SECTORS,
                "unexpected total_blocks=%u", (uint32_t)dev.total_blocks);

    buf_a = (uint8_t *)osal_dma_alloc(65536u, 4096u, &phys_tmp);
    buf_b = (uint8_t *)osal_dma_alloc(65536u, 4096u, &phys_tmp);
    TEST_ASSERT(buf_a && buf_b, "dma alloc failed");

    /* 3. Read pre-filled LBA 0..15 and >2 GiB LBA 5000000..5000007 */
    rc = nvme_rw_sync(&dev, 0, 0u, 16u, buf_a);
    TEST_ASSERT(rc == NVME_OK, "nvme read LBA 0..15 failed: %d", rc);
    verify_prefilled(buf_a, 0u, 16u);

    rc = nvme_rw_sync(&dev, 0, HIGH_LBA, 8u, buf_a);
    TEST_ASSERT(rc == NVME_OK, "nvme read HIGH_LBA failed: %d", rc);
    verify_prefilled(buf_a, HIGH_LBA, 8u);

    /* 4. 64 KiB write + readback (16 PRP entries via PRP list) */
    for (i = 0u; i < 65536u; i++) {
        buf_a[i] = (uint8_t)((i * 31u + 0x13u) ^ (i >> 8));
    }
    rc = nvme_rw_sync(&dev, 1, 200u, 128u, buf_a);
    TEST_ASSERT(rc == NVME_OK, "nvme 64K write failed: %d", rc);
    memset(buf_b, 0, 65536u);
    rc = nvme_rw_sync(&dev, 0, 200u, 128u, buf_b);
    TEST_ASSERT(rc == NVME_OK, "nvme 64K readback failed: %d", rc);
    TEST_ASSERT(memcmp(buf_a, buf_b, 65536u) == 0, "nvme 64K verify mismatch");

    /* 4b. 512 KiB (1024-sector, 128-page) + unaligned (+512B, 129-page) PRP list transfer */
    TEST_ASSERT(dev.max_xfer_bytes >= 524288u,
                "expected unlocked max_xfer_bytes >= 512K, got %u", dev.max_xfer_bytes);
    {
        uint8_t *big_a = (uint8_t *)osal_dma_alloc(524288u + 4096u, 4096u, &phys_tmp);
        uint8_t *big_b = (uint8_t *)osal_dma_alloc(524288u + 4096u, 4096u, &phys_tmp);
        TEST_ASSERT(big_a && big_b, "512K dma alloc failed");
        for (i = 0u; i < 524288u; i++) {
            big_a[512u + i] = (uint8_t)((i * 29u + 0x57u) ^ (i >> 9));
        }
        rc = nvme_rw_sync(&dev, 1, 2048u, 1024u, big_a + 512u);
        TEST_ASSERT(rc == NVME_OK, "nvme 512K (+512B) write failed: %d", rc);
        memset(big_b, 0, 524288u + 4096u);
        rc = nvme_rw_sync(&dev, 0, 2048u, 1024u, big_b);
        TEST_ASSERT(rc == NVME_OK, "nvme 512K readback failed: %d", rc);
        TEST_ASSERT(memcmp(big_a + 512u, big_b, 524288u) == 0, "nvme 512K verify mismatch");
    }

    /* 5. Scatter-gather non-contiguous 6-page PRP list write + async readback */
    for (i = 0u; i < 6u; i++) {
        sg_pages[i] = (uint8_t *)osal_dma_alloc(4096u, 4096u, &phys_tmp);
        TEST_ASSERT(sg_pages[i] != NULL, "sg page alloc failed");
        memset(sg_pages[i], (int)(0xB0u + i), 4096u);
        sg[i].phys_addr = phys_tmp;
        sg[i].len = 4096u;
    }
    rc = nvme_rw_sg_sync(&dev, 1, 400u, 48u, sg, 6u);
    TEST_ASSERT(rc == NVME_OK, "nvme SG write failed: %d", rc);

    /* Async readback via nvme_start_io_sg + nvme_handle_irq */
    for (i = 0u; i < 6u; i++) memset(sg_pages[i], 0, 4096u);
    rc = nvme_start_io_sg(&dev, 0, 400u, 48u, sg, 6u);
    TEST_ASSERT(rc == NVME_OK, "nvme async start failed: %d", rc);
    {
        int done = 0, st = NVME_ERR_TIMEOUT;
        uint32_t loops = 200000u;
        while (loops-- > 0u && !done) {
            (void)nvme_handle_irq(&dev, &done, &st);
            if (!done) udelay(5u);
        }
        TEST_ASSERT(done && st == NVME_OK, "nvme async read failed: done=%d st=%d", done, st);
    }
    for (i = 0u; i < 6u; i++) {
        uint32_t j;
        for (j = 0u; j < 4096u; j++) {
            TEST_ASSERT(sg_pages[i][j] == (uint8_t)(0xB0u + i),
                        "nvme SG mismatch page %u off %u", i, j);
        }
    }

    /* 6. Multi-slot concurrent QD=16 async write + readback stress test */
    {
        #define TEST_QD 16u
        uint8_t *slot_bufs[TEST_QD];
        uint64_t slot_phys[TEST_QD];
        uint8_t  done_mask[TEST_QD];
        uint32_t s, completed;

        for (s = 0u; s < TEST_QD; s++) {
            uint32_t j;
            slot_bufs[s] = (uint8_t *)osal_dma_alloc(4096u, 4096u, &slot_phys[s]);
            TEST_ASSERT(slot_bufs[s] != NULL, "QD slot alloc failed");
            for (j = 0u; j < 4096u; j++) {
                slot_bufs[s][j] = (uint8_t)(((s + 1u) * 37u + j * 13u) & 0xFFu);
            }
            done_mask[s] = 0u;
        }

        /* Submit all 16 writes concurrently before polling */
        for (s = 0u; s < TEST_QD; s++) {
            nvme_sg_entry_t sge;
            sge.phys_addr = slot_phys[s];
            sge.len = 4096u;
            rc = nvme_submit_io_slot(&dev, (uint16_t)s, 1, 600u + (uint64_t)s * 8u, 8u, &sge, 1u);
            TEST_ASSERT(rc == NVME_OK, "QD write submit slot %u failed: %d", s, rc);
        }

        completed = 0u;
        {
            uint32_t loops = 200000u;
            while (loops-- > 0u && completed < TEST_QD) {
                uint16_t got_slot = 0xFFFFu;
                int st = NVME_ERR_IO;
                int any = 0;
                while (nvme_poll_cqe(&dev, &got_slot, &st) > 0) {
                    any = 1;
                    TEST_ASSERT(st == NVME_OK, "QD write CQE error slot=%u st=%d", got_slot, st);
                    TEST_ASSERT(got_slot < TEST_QD && !done_mask[got_slot],
                                "QD write bad/dup slot=%u", got_slot);
                    done_mask[got_slot] = 1u;
                    completed++;
                }
                if (any) nvme_commit_cq(&dev);
                else udelay(5u);
            }
            TEST_ASSERT(completed == TEST_QD, "QD write completed=%u/%u", completed, TEST_QD);
        }

        /* Clear buffers and submit all 16 reads concurrently */
        for (s = 0u; s < TEST_QD; s++) {
            nvme_sg_entry_t sge;
            memset(slot_bufs[s], 0, 4096u);
            done_mask[s] = 0u;
            sge.phys_addr = slot_phys[s];
            sge.len = 4096u;
            rc = nvme_submit_io_slot(&dev, (uint16_t)s, 0, 600u + (uint64_t)s * 8u, 8u, &sge, 1u);
            TEST_ASSERT(rc == NVME_OK, "QD read submit slot %u failed: %d", s, rc);
        }

        completed = 0u;
        {
            uint32_t loops = 200000u;
            while (loops-- > 0u && completed < TEST_QD) {
                uint16_t got_slot = 0xFFFFu;
                int st = NVME_ERR_IO;
                int any = 0;
                while (nvme_poll_cqe(&dev, &got_slot, &st) > 0) {
                    any = 1;
                    TEST_ASSERT(st == NVME_OK, "QD read CQE error slot=%u st=%d", got_slot, st);
                    TEST_ASSERT(got_slot < TEST_QD && !done_mask[got_slot],
                                "QD read bad/dup slot=%u", got_slot);
                    done_mask[got_slot] = 1u;
                    completed++;
                }
                if (any) nvme_commit_cq(&dev);
                else udelay(5u);
            }
            TEST_ASSERT(completed == TEST_QD, "QD read completed=%u/%u", completed, TEST_QD);
        }

        for (s = 0u; s < TEST_QD; s++) {
            uint32_t j;
            for (j = 0u; j < 4096u; j++) {
                uint8_t exp = (uint8_t)(((s + 1u) * 37u + j * 13u) & 0xFFu);
                TEST_ASSERT(slot_bufs[s][j] == exp,
                            "QD read verify mismatch slot=%u off=%u", s, j);
            }
        }

        /* 7. Verify non-DWORD-aligned PRP1 cleanly returns NVME_ERR_UNALIGNED */
        {
            nvme_sg_entry_t bad_sg;
            bad_sg.phys_addr = slot_phys[0] + 2u;
            bad_sg.len = 512u;
            rc = nvme_submit_io_slot(&dev, 0u, 0, 0u, 1u, &bad_sg, 1u);
            TEST_ASSERT(rc == NVME_ERR_UNALIGNED, "expected NVME_ERR_UNALIGNED, got %d", rc);
        }
    }

    /* 8. Flush, clean shutdown (CC.SHN_NORMAL -> CSTS.SHST_CMPLT), and post-shutdown re-init */
    rc = nvme_flush_sync(&dev);
    TEST_ASSERT(rc == NVME_OK, "nvme flush failed: %d", rc);
    nvme_shutdown(&dev);
    TEST_ASSERT((osal_r32((volatile void *)(uintptr_t)pci.bar[0], NVME_REG_CSTS) &
                 NVME_CSTS_SHST_MASK) == NVME_CSTS_SHST_CMPLT,
                "expected CSTS.SHST_CMPLT after nvme_shutdown");

    nvme_setup(&dev, (volatile void *)(uintptr_t)pci.bar[0]);
    rc = nvme_init(&dev, 1);
    TEST_ASSERT(rc == NVME_OK && dev.ready == 1u, "post-shutdown nvme_init failed: %d", rc);
    memset(buf_b, 0, 65536u);
    rc = nvme_rw_sync(&dev, 0, 200u, 128u, buf_b);
    TEST_ASSERT(rc == NVME_OK && memcmp(buf_a, buf_b, 65536u) == 0,
                "post-shutdown 64K readback mismatch: %d", rc);
    nvme_shutdown(&dev);

    kprintf("TEST PASS: nvme\n");
    qemu_exit(0x10);
}
