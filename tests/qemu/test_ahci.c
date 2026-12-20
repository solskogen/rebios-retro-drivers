/*
 * test_ahci.c - Bare-metal QEMU Q35 ICH9 AHCI test suite for common/hwcore/ahci_core.c
 */
#include "libk.h"
#include "ahci_core.h"

#define EXPECTED_SECTORS 6291456u /* 3 GiB */
#define HIGH_LBA         5000000u /* > 2 GiB (exercises LBA48 DMA EXT) */
#define MAGIC_TAG        0x41484349u /* 'ICHA' LE */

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
        buf[i] = (uint8_t)(((lba * 29u) ^ (i * 19u) ^ 0xC3u) & 0xFFu);
    }
}

static void verify_prefilled(const uint8_t *buf, uint32_t lba, uint32_t count) {
    uint8_t exp[512];
    uint32_t s;
    for (s = 0u; s < count; s++) {
        fill_expected(lba + s, exp);
        TEST_ASSERT(memcmp(buf + s * 512u, exp, 512u) == 0,
                    "ahci prefilled mismatch at LBA %u", lba + s);
    }
}

void test_main(void) {
    pci_dev_t pci;
    ahci_hba_t hba;
    uint8_t *buf_a, *buf_b;
    uint8_t *sg_pages[5];
    ahci_sg_entry_t sg[5];
    uint64_t phys_tmp;
    int rc;
    uint32_t i;

    /* 1. Discover Q35 ICH9 AHCI controller (class 01:06:01, ABAR on BAR5) */
    rc = pci_find(0xFFFFu, 0xFFFFu, 0x010601u, 0, &pci);
    TEST_ASSERT(rc == 0, "AHCI controller not found");
    TEST_ASSERT(pci.bar[5] != 0u && !pci.bar_is_io[5], "invalid AHCI BAR5");
    kprintf("ahci: found PCI %04x:%04x BAR5=0x%llx\n", pci.vendor, pci.device, pci.bar[5]);

    /* 2. Initialize HBA & verify port 0 SATA disk + empty ports 1..5 */
    ahci_setup(&hba, (volatile void *)(uintptr_t)pci.bar[5]);
    rc = ahci_init(&hba, 1);
    TEST_ASSERT(rc == AHCI_OK, "ahci_init failed: %d", rc);
    TEST_ASSERT(hba.num_present == 1u && hba.ports[0].present == 1u,
                "expected 1 drive on port 0 (got %u)", hba.num_present);
    TEST_ASSERT(hba.ports[0].lba48 == 1u, "expected LBA48 support");
    TEST_ASSERT(hba.ports[0].sector_count == EXPECTED_SECTORS,
                "unexpected sector_count=%u", (uint32_t)hba.ports[0].sector_count);

    buf_a = (uint8_t *)osal_dma_alloc(32768u, 4096u, &phys_tmp);
    buf_b = (uint8_t *)osal_dma_alloc(32768u, 4096u, &phys_tmp);
    TEST_ASSERT(buf_a && buf_b, "dma alloc failed");

    /* 3. Read pre-filled LBA 0..15 and >2 GiB LBA 5000000..5000007 */
    rc = ahci_rw_sync(&hba, 0u, 0, 0u, 16u, buf_a);
    TEST_ASSERT(rc == AHCI_OK, "ahci read LBA 0..15 failed: %d", rc);
    verify_prefilled(buf_a, 0u, 16u);

    rc = ahci_rw_sync(&hba, 0u, 0, HIGH_LBA, 8u, buf_a);
    TEST_ASSERT(rc == AHCI_OK, "ahci read HIGH_LBA failed: %d", rc);
    verify_prefilled(buf_a, HIGH_LBA, 8u);

    /* 4. 32 KiB LBA48 DMA write + readback */
    for (i = 0u; i < 32768u; i++) {
        buf_a[i] = (uint8_t)((i * 23u + 0x55u) ^ (i >> 6));
    }
    rc = ahci_rw_sync(&hba, 0u, 1, 100u, 64u, buf_a);
    TEST_ASSERT(rc == AHCI_OK, "ahci 32K write failed: %d", rc);
    memset(buf_b, 0, 32768u);
    rc = ahci_rw_sync(&hba, 0u, 0, 100u, 64u, buf_b);
    TEST_ASSERT(rc == AHCI_OK, "ahci 32K readback failed: %d", rc);
    TEST_ASSERT(memcmp(buf_a, buf_b, 32768u) == 0, "ahci 32K verify mismatch");

    /* 5. Multi-page PRDT scatter-gather write + async IRQ readback */
    for (i = 0u; i < 5u; i++) {
        sg_pages[i] = (uint8_t *)osal_dma_alloc(4096u, 4096u, &phys_tmp);
        TEST_ASSERT(sg_pages[i] != NULL, "sg page alloc failed");
        memset(sg_pages[i], (int)(0x60u + i), 4096u);
        sg[i].phys_addr = phys_tmp;
        sg[i].len = 4096u;
    }
    rc = ahci_rw_sg_sync(&hba, 0u, 1, 300u, 40u, sg, 5u);
    TEST_ASSERT(rc == AHCI_OK, "ahci SG write failed: %d", rc);

    for (i = 0u; i < 5u; i++) memset(sg_pages[i], 0, 4096u);
    rc = ahci_start_io_sg(&hba, 0u, 0, 300u, 40u, sg, 5u);
    TEST_ASSERT(rc == AHCI_OK, "ahci async read start failed: %d", rc);
    {
        int done = 0, st = AHCI_ERR_TIMEOUT;
        uint8_t got_port = 0xFFu;
        uint32_t loops = 200000u;
        while (loops-- > 0u && !done) {
            (void)ahci_handle_irq(&hba, &done, &got_port, &st);
            if (!done) udelay(5u);
        }
        TEST_ASSERT(done && got_port == 0u && st == AHCI_OK,
                    "ahci async read failed: done=%d port=%u st=%d", done, got_port, st);
    }
    for (i = 0u; i < 5u; i++) {
        uint32_t j;
        for (j = 0u; j < 4096u; j++) {
            TEST_ASSERT(sg_pages[i][j] == (uint8_t)(0x60u + i),
                        "ahci SG mismatch page %u off %u", i, j);
        }
    }

    /* 6. Flush & shutdown */
    rc = ahci_flush_sync(&hba, 0u);
    TEST_ASSERT(rc == AHCI_OK, "ahci flush failed: %d", rc);
    ahci_shutdown(&hba);

    kprintf("TEST PASS: ahci\n");
    qemu_exit(0x10);
}
