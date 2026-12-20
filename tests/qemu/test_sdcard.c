/*
 * test_sdcard.c - Bare-metal QEMU test suite for SD/SDHC support in common/hwcore/sdhci_core.c
 */
#include "libk.h"
#include "sdhci_core.h"

#define EXPECTED_SECTORS 131072u /* 64 MiB */
#define MAGIC_TAG        0x53444843u /* 'CHDS' LE */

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
        buf[i] = (uint8_t)(((lba * 31u) ^ (i * 11u) ^ 0x3Cu) & 0xFFu);
    }
}

static void verify_prefilled(const uint8_t *buf, uint32_t lba, uint32_t count) {
    uint8_t exp[512];
    uint32_t s;
    for (s = 0u; s < count; s++) {
        fill_expected(lba + s, exp);
        TEST_ASSERT(memcmp(buf + s * 512u, exp, 512u) == 0,
                    "sdcard prefilled mismatch at LBA %u", lba + s);
    }
}

void test_main(void) {
    pci_dev_t dev;
    sdhci_host_t host;
    uint8_t *buf_a, *buf_b;
    uint64_t phys_tmp;
    int rc;
    uint32_t i;

    rc = pci_find(0xFFFFu, 0xFFFFu, 0x080501u, 0, &dev);
    TEST_ASSERT(rc == 0, "sdhci-pci not found");
    TEST_ASSERT(dev.bar[0] != 0u && !dev.bar_is_io[0], "invalid sdhci BAR0");

    /* 1. Explicit SD card init (SDHCI_QUIRK_SD_CARD) */
    sdhci_host_setup(&host, (volatile void *)(uintptr_t)dev.bar[0], SDHCI_QUIRK_SD_CARD);
    rc = sdhci_init(&host);
    TEST_ASSERT(rc == SDHCI_OK, "sdhci_init(SD) failed: %d", rc);
    TEST_ASSERT(host.card_ready == 1u && host.is_sd == 1u, "expected ready SD card");
    TEST_ASSERT(host.bus_width == 4u, "expected 4-bit SD bus width, got %u", host.bus_width);
    TEST_ASSERT(host.sector_count == EXPECTED_SECTORS,
                "unexpected SD sector_count=%u", host.sector_count);

    buf_a = (uint8_t *)osal_dma_alloc(16384u, 4096u, &phys_tmp);
    buf_b = (uint8_t *)osal_dma_alloc(16384u, 4096u, &phys_tmp);
    TEST_ASSERT(buf_a && buf_b, "dma alloc failed");

    /* 2. Read pre-filled sectors via ADMA2 */
    rc = sdhci_rw_adma(&host, 0, 0u, 16u, buf_a);
    TEST_ASSERT(rc == SDHCI_OK, "SD ADMA2 read failed: %d", rc);
    verify_prefilled(buf_a, 0u, 16u);

    /* 3. Write + readback via ADMA2 and cross-verify via PIO */
    for (i = 0u; i < 16384u; i++) {
        buf_a[i] = (uint8_t)((i * 19u + 0x77u) ^ (i >> 5));
    }
    rc = sdhci_rw_adma(&host, 1, 100u, 32u, buf_a);
    TEST_ASSERT(rc == SDHCI_OK, "SD ADMA2 write failed: %d", rc);
    memset(buf_b, 0, 16384u);
    rc = sdhci_rw_pio(&host, 0, 100u, 32u, buf_b);
    TEST_ASSERT(rc == SDHCI_OK, "SD PIO readback failed: %d", rc);
    TEST_ASSERT(memcmp(buf_a, buf_b, 16384u) == 0, "SD ADMA2/PIO verify mismatch");

    /* 4. Flush cache is a clean no-op on SD */
    TEST_ASSERT(sdhci_flush_cache(&host) == SDHCI_OK, "SD flush failed");
    sdhci_shutdown(&host);

    /* 5. Re-init without SDHCI_QUIRK_SD_CARD to verify CMD1->SD automatic fallback */
    sdhci_host_setup(&host, (volatile void *)(uintptr_t)dev.bar[0], 0u);
    rc = sdhci_init(&host);
    TEST_ASSERT(rc == SDHCI_OK && host.is_sd == 1u && host.sector_count == EXPECTED_SECTORS,
                "SD automatic fallback from CMD1 failed: rc=%d is_sd=%u", rc, host.is_sd);
    sdhci_shutdown(&host);

    kprintf("TEST PASS: sdcard\n");
    qemu_exit(0x10);
}
