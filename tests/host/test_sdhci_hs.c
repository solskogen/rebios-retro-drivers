/*
 * test_sdhci_hs.c - Host unit test for SDHCI DDR52 / HS200 / HS400 / HS400ES
 *
 * Models a strict SDHCI v3.00 host controller + JEDEC eMMC 5.1 device state
 * machine via OSAL_MOCK_MMIO to verify:
 *   1. Intel GLK (8086:31CC, Radxa X2L): HS200 CMD21 tuning -> HS -> DDR8 -> HS400
 *      (preserving TUNED_CLK, pulsing SDHCI_RESET_DATA after tuning, never setting
 *      HS400_ES on GLK, and enabling EXT_CSD_CACHE_CTRL).
 *   2. Intel ADL-N (8086:54C4, LattePanda Iota): direct HS400ES negotiation via
 *      EXT_CSD_BUS_WIDTH_STROBE + INTEL_HS400_ES_REG (0x78 bit 0) without CMD21.
 *   3. Standalone HS200 (200 MHz 8-bit SDR + CMD21 tuning + pre-tune CMD13 CRC tolerance).
 *   4. Standalone DDR52 (50 MHz 8-bit DDR, UHS_DDR50).
 *   5. Progressive clean-reset fallbacks:
 *        HS400ES fail -> HS400 -> HS200 -> DDR52 -> HS52 -> BC25.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#define OSAL_NO_STRING_PROTOS 1
#include "sdhci_core.h"

typedef struct mock_sdhci_emmc {
    uint8_t  regs[0x100];
    uint32_t caps;
    uint32_t caps1;
    uint16_t host_ver;

    /* Host derived state */
    uint32_t host_clk_hz;
    int      clock_glitch_seen;
    int      es_ever_set;
    int      lingering_tuning_buf;

    /* Emulated eMMC 5.1 card state */
    int      card_idle;
    int      card_selected;
    uint16_t card_rca;
    uint8_t  card_bus_width; /* 1, 4, 8 */
    uint8_t  card_ddr;       /* 0 or 1 */
    uint8_t  card_enh_strobe;/* 0 or 1 */
    uint8_t  card_hs_timing; /* EXT_CSD_TIMING_* */
    uint8_t  card_power_class;
    uint8_t  card_cache_ctrl;
    int      card_tuned;
    uint32_t tuning_taps;
    uint32_t reset_all_count;
    uint32_t cmd0_count;
    uint32_t acmd23_count;
    uint32_t acmd12_count;
    uint32_t last_acmd23_arg;

    uint8_t  ext_csd_rom[512];
    uint8_t  pio_buf[512];
    uint32_t pio_pos;
    uint32_t pio_len;

    /* Fault injection flags */
    int      fault_hs400es;
    int      fault_hs400;
    int      fault_hs200_tuning;
    int      fault_hs200_pretune_crc;
    int      fault_ddr52;
    int      fault_hs;
    int      fault_acmd23_once;
} mock_sdhci_emmc_t;

static mock_sdhci_emmc_t g_mock;
static uint8_t g_adma_arena[4096] __attribute__((aligned(64)));

void *osal_dma_alloc(size_t size, size_t align, uint64_t *phys) {
    (void)align;
    if (size > sizeof(g_adma_arena)) {
        return NULL;
    }
    memset(g_adma_arena, 0, size);
    /* Return fake 32-bit physical address below 4 GiB */
    *phys = 0x10000000ULL;
    return g_adma_arena;
}

void osal_dma_free(void *va, size_t size) {
    (void)va;
    (void)size;
}

void *osal_alloc(size_t size) {
    return calloc(1, size);
}

void osal_free(void *p) {
    free(p);
}

uint64_t osal_virt_to_phys(const void *va) {
    (void)va;
    return 0x10001000ULL;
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

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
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

static uint8_t mock_host_bus_width(const mock_sdhci_emmc_t *m) {
    uint8_t ctrl = m->regs[SDHCI_HOST_CONTROL];
    if (ctrl & SDHCI_CTRL_8BITBUS) return 8u;
    if (ctrl & SDHCI_CTRL_4BITBUS) return 4u;
    return 1u;
}

/* Verify that host controller timing/clock/voltage/strobe strictly match the card! */
static int mock_link_timing_valid(const mock_sdhci_emmc_t *m, int is_data_phase) {
    uint16_t ctrl2 = rd_le16(&m->regs[SDHCI_HOST_CONTROL2]);
    uint16_t uhs   = (uint16_t)(ctrl2 & SDHCI_CTRL_UHS_MASK);
    uint8_t  ctrl  = m->regs[SDHCI_HOST_CONTROL];
    int      v18   = (ctrl2 & SDHCI_CTRL_VDD_180) ? 1 : 0;
    int      host_es = (rd_le32(&m->regs[SDHCI_INTEL_HS400_ES_REG]) & SDHCI_INTEL_HS400_ES_BIT) ? 1 : 0;

    int      card_es_active = (m->card_hs_timing == EXT_CSD_TIMING_HS400 && m->card_enh_strobe) ? 1 : 0;

    if (card_es_active != host_es) {
        return 0;
    }

    if (m->card_hs_timing == EXT_CSD_TIMING_HS400) {
        if (!v18 || uhs != SDHCI_CTRL_HS400 || !(ctrl & SDHCI_CTRL_HISPD)) return 0;
        if (m->card_bus_width != 8u || mock_host_bus_width(m) != 8u || !m->card_ddr) return 0;
        if (m->host_clk_hz < 100000000u || m->host_clk_hz > 200000000u) return 0;
        if (m->card_enh_strobe) {
            if (m->fault_hs400es) return 0;
        } else {
            /* Standard HS400 requires prior HS200 tuning with TUNED_CLK preserved */
            if (!m->card_tuned || !(ctrl2 & SDHCI_CTRL_TUNED_CLK)) return 0;
            if (is_data_phase && m->fault_hs400) return 0;
        }
        return 1;
    }

    if (m->card_hs_timing == EXT_CSD_TIMING_HS200) {
        if (!v18 || uhs != SDHCI_CTRL_UHS_SDR104 || !(ctrl & SDHCI_CTRL_HISPD)) return 0;
        if (m->card_ddr || m->card_bus_width < 4u) return 0;
        if (is_data_phase) {
            if (!m->card_tuned || !(ctrl2 & SDHCI_CTRL_TUNED_CLK)) return 0;
            if (m->lingering_tuning_buf) return 0;
            if (m->host_clk_hz < 100000000u || m->host_clk_hz > 200000000u) return 0;
        }
        return 1;
    }

    if (m->card_hs_timing == EXT_CSD_TIMING_HS) {
        if (!(ctrl & SDHCI_CTRL_HISPD) || m->host_clk_hz > 52000000u) return 0;
        if (m->fault_hs) return 0;
        /* In JEDEC eMMC, DDR applies only to DAT[7:0]; CMD/R1 responses remain SDR */
        if (is_data_phase && m->card_ddr) {
            if (!v18 || uhs != SDHCI_CTRL_UHS_DDR50) return 0;
            if (m->fault_ddr52) return 0;
        } else if (uhs != SDHCI_CTRL_UHS_SDR25 &&
                   uhs != SDHCI_CTRL_UHS_SDR12 &&
                   uhs != SDHCI_CTRL_UHS_DDR50) {
            return 0;
        }
        return 1;
    }

    /* EXT_CSD_TIMING_BC */
    if (m->card_ddr || m->host_clk_hz > 26000000u) return 0;
    return 1;
}

static void mock_reset_host_regs(mock_sdhci_emmc_t *m) {
    memset(m->regs, 0, sizeof(m->regs));
    wr_le16(&m->regs[SDHCI_HOST_VERSION], m->host_ver);
    wr_le32(&m->regs[SDHCI_CAPABILITIES], m->caps);
    wr_le32(&m->regs[SDHCI_CAPABILITIES_1], m->caps1);
    wr_le32(&m->regs[SDHCI_PRESENT_STATE], SDHCI_CARD_PRESENT | SDHCI_DATA_0_LVL_MASK);
    m->host_clk_hz = 0u;
    m->lingering_tuning_buf = 0;
}

static void mock_reset_card_to_idle(mock_sdhci_emmc_t *m) {
    m->card_idle = 1;
    m->card_selected = 0;
    m->card_rca = 0u;
    m->card_bus_width = 1u;
    m->card_ddr = 0u;
    m->card_enh_strobe = 0u;
    m->card_hs_timing = EXT_CSD_TIMING_BC;
    m->card_power_class = 0u;
    m->card_cache_ctrl = 0u;
    m->card_tuned = 0;
    m->tuning_taps = 0u;
}

static void mock_exec_cmd(mock_sdhci_emmc_t *m, uint16_t cmd_reg) {
    uint8_t opcode = (uint8_t)((cmd_reg >> 8) & 0x3Fu);
    uint8_t flags  = (uint8_t)(cmd_reg & 0xFFu);
    uint32_t arg   = rd_le32(&m->regs[SDHCI_ARGUMENT]);
    uint16_t ctrl2 = rd_le16(&m->regs[SDHCI_HOST_CONTROL2]);

    /* Hardware tuning path (CMD21) */
    if (opcode == MMC_SEND_TUNING_BLOCK_HS200) {
        uint16_t blksz = (uint16_t)(rd_le16(&m->regs[SDHCI_BLOCK_SIZE]) & 0xFFFu);
        uint16_t xfer  = rd_le16(&m->regs[SDHCI_TRANSFER_MODE]);
        uint32_t ien   = rd_le32(&m->regs[SDHCI_INT_ENABLE]);
        uint16_t want_blksz = (mock_host_bus_width(m) == 8u) ? 128u : 64u;

        if (!(ctrl2 & SDHCI_CTRL_EXEC_TUNING) ||
            ien != SDHCI_INT_DATA_AVAIL ||
            xfer != SDHCI_TRNS_READ ||
            blksz != want_blksz ||
            m->card_hs_timing != EXT_CSD_TIMING_HS200 ||
            (ctrl2 & SDHCI_CTRL_UHS_MASK) != SDHCI_CTRL_UHS_SDR104 ||
            m->host_clk_hz < 100000000u) {
            /* Invalid tuning configuration: time out without Buffer Read Ready */
            return;
        }

        m->tuning_taps++;
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_DATA_AVAIL);

        if (!m->fault_hs200_tuning && m->tuning_taps >= 8u) {
            ctrl2 &= (uint16_t)~SDHCI_CTRL_EXEC_TUNING;
            ctrl2 |= SDHCI_CTRL_TUNED_CLK;
            wr_le16(&m->regs[SDHCI_HOST_CONTROL2], ctrl2);
            m->card_tuned = 1;
            m->lingering_tuning_buf = 1; /* Must be cleared by SDHCI_RESET_DATA on Intel */
        } else if (m->fault_hs200_tuning && m->tuning_taps >= SDHCI_MAX_TUNING_LOOP) {
            ctrl2 &= (uint16_t)~(SDHCI_CTRL_EXEC_TUNING | SDHCI_CTRL_TUNED_CLK);
            wr_le16(&m->regs[SDHCI_HOST_CONTROL2], ctrl2);
        }
        return;
    }

    switch (opcode) {
    case MMC_GO_IDLE_STATE:
        m->cmd0_count++;
        mock_reset_card_to_idle(m);
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE);
        return;

    case MMC_SEND_OP_COND:
        m->card_idle = 0;
        wr_le32(&m->regs[SDHCI_RESPONSE], 0xC0FF8080u); /* Ready + High Capacity */
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE);
        return;

    case MMC_ALL_SEND_CID:
        wr_le32(&m->regs[SDHCI_RESPONSE + 0], 0x11223344u);
        wr_le32(&m->regs[SDHCI_RESPONSE + 4], 0x55667788u);
        wr_le32(&m->regs[SDHCI_RESPONSE + 8], 0x99AABBCCu);
        wr_le32(&m->regs[SDHCI_RESPONSE + 12], 0x00150100u);
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE);
        return;

    case MMC_SET_RELATIVE_ADDR:
        m->card_rca = (uint16_t)(arg >> 16);
        wr_le32(&m->regs[SDHCI_RESPONSE], (3u << 9) | MMC_R1_READY_FOR_DATA);
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE);
        return;

    case MMC_SEND_CSD:
        wr_le32(&m->regs[SDHCI_RESPONSE + 0], 0u);
        wr_le32(&m->regs[SDHCI_RESPONSE + 4], 0u);
        wr_le32(&m->regs[SDHCI_RESPONSE + 8], 0x00290000u);
        /* Pre-shift CRC-stripped R2[119:96]: CSD_STRUCTURE=3, SPEC_VERS=4 -> 0x00D00000 */
        wr_le32(&m->regs[SDHCI_RESPONSE + 12], 0x00D00000u);
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE);
        return;

    case MMC_SELECT_CARD:
        m->card_selected = 1;
        wr_le32(&m->regs[SDHCI_RESPONSE], (MMC_R1_STATE_TRAN << 9) | MMC_R1_READY_FOR_DATA);
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE | SDHCI_INT_DATA_END);
        return;

    case MMC_SEND_STATUS:
        if (!mock_link_timing_valid(m, 0)) {
            wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT);
            return;
        }
        if (m->card_hs_timing == EXT_CSD_TIMING_HS200 && !m->card_tuned && m->fault_hs200_pretune_crc) {
            wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_ERROR | SDHCI_INT_CRC);
            return;
        }
        wr_le32(&m->regs[SDHCI_RESPONSE], (MMC_R1_STATE_TRAN << 9) | MMC_R1_READY_FOR_DATA);
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE);
        return;

    case MMC_SWITCH: {
        uint8_t access = (uint8_t)((arg >> 24) & 0x3u);
        uint8_t index  = (uint8_t)((arg >> 16) & 0xFFu);
        uint8_t val    = (uint8_t)((arg >> 8) & 0xFFu);

        if (!mock_link_timing_valid(m, 0) || access != MMC_SWITCH_MODE_WRITE_BYTE) {
            wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_ERROR | SDHCI_INT_CRC);
            return;
        }

        if (index == EXT_CSD_BUS_WIDTH) {
            uint8_t wbits = (uint8_t)(val & 0x0Fu);
            m->card_enh_strobe = (val & EXT_CSD_BUS_WIDTH_STROBE) ? 1u : 0u;
            if (wbits == EXT_CSD_BUS_WIDTH_1) { m->card_bus_width = 1u; m->card_ddr = 0u; }
            else if (wbits == EXT_CSD_BUS_WIDTH_4) { m->card_bus_width = 4u; m->card_ddr = 0u; }
            else if (wbits == EXT_CSD_BUS_WIDTH_8) { m->card_bus_width = 8u; m->card_ddr = 0u; }
            else if (wbits == EXT_CSD_DDR_BUS_WIDTH_4) { m->card_bus_width = 4u; m->card_ddr = 1u; }
            else if (wbits == EXT_CSD_DDR_BUS_WIDTH_8) { m->card_bus_width = 8u; m->card_ddr = 1u; }
        } else if (index == EXT_CSD_HS_TIMING) {
            m->card_hs_timing = (uint8_t)(val & 0x0Fu);
        } else if (index == EXT_CSD_POWER_CLASS) {
            m->card_power_class = val;
        } else if (index == EXT_CSD_CACHE_CTRL) {
            m->card_cache_ctrl = val;
        }

        wr_le32(&m->regs[SDHCI_RESPONSE], (MMC_R1_STATE_TRAN << 9) | MMC_R1_READY_FOR_DATA);
        wr_le32(&m->regs[SDHCI_INT_STATUS],
                SDHCI_INT_RESPONSE |
                (((flags & 0x03u) == SDHCI_CMD_RESP_SHORT_BUSY) ? SDHCI_INT_DATA_END : 0u));
        return;
    }

    case MMC_SEND_EXT_CSD: {
        uint32_t i;
        if (!mock_link_timing_valid(m, 1)) {
            wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_ERROR | SDHCI_INT_DATA_CRC);
            return;
        }
        memcpy(m->pio_buf, m->ext_csd_rom, 512u);
        m->pio_buf[EXT_CSD_HS_TIMING] = m->card_hs_timing;
        m->pio_buf[EXT_CSD_CACHE_CTRL] = m->card_cache_ctrl;
        /* Simulate physical bus width mismatch scrambling bytes on DAT[7:0] */
        if (mock_host_bus_width(m) != m->card_bus_width) {
            for (i = 0u; i < 512u; i++) {
                m->pio_buf[i] ^= 0xA5u;
            }
        }
        m->pio_pos = 0u;
        m->pio_len = 512u;
        wr_le32(&m->regs[SDHCI_RESPONSE], (MMC_R1_STATE_TRAN << 9) | MMC_R1_READY_FOR_DATA);
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE | SDHCI_INT_DATA_AVAIL);
        wr_le32(&m->regs[SDHCI_PRESENT_STATE],
                rd_le32(&m->regs[SDHCI_PRESENT_STATE]) | SDHCI_DATA_AVAILABLE);
        return;
    }

    case MMC_READ_MULTIPLE_BLOCK:
    case MMC_WRITE_MULTIPLE_BLOCK: {
        uint16_t xfer = rd_le16(&m->regs[SDHCI_TRANSFER_MODE]);
        uint16_t blks = rd_le16(&m->regs[SDHCI_BLOCK_COUNT]);

        if (!mock_link_timing_valid(m, 1)) {
            wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_ERROR | SDHCI_INT_DATA_CRC);
            return;
        }
        if ((xfer & SDHCI_TRNS_AUTO_CMD23) != 0u) {
            if (m->fault_acmd23_once) {
                m->fault_acmd23_once = 0;
                wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_ERROR | SDHCI_INT_AUTO_CMD_ERR);
                return;
            }
            m->acmd23_count++;
            m->last_acmd23_arg = rd_le32(&m->regs[SDHCI_ARGUMENT2]);
            /* Poison RESPONSE[3] with stale high error bits (0xD0000000) to prove
             * Auto-CMD23 completion does NOT misread RESPONSE[3] as Auto-CMD12 R1b! */
            wr_le32(&m->regs[SDHCI_RESPONSE + 12], 0xD0000000u);
        } else if ((xfer & SDHCI_TRNS_AUTO_CMD12) != 0u) {
            m->acmd12_count++;
            wr_le32(&m->regs[SDHCI_RESPONSE + 12], (MMC_R1_STATE_TRAN << 9) | MMC_R1_READY_FOR_DATA);
        }
        (void)blks;
        wr_le32(&m->regs[SDHCI_RESPONSE], (MMC_R1_STATE_TRAN << 9) | MMC_R1_READY_FOR_DATA);
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_RESPONSE | SDHCI_INT_DATA_END);
        return;
    }

    default:
        wr_le32(&m->regs[SDHCI_INT_STATUS], SDHCI_INT_ERROR | SDHCI_INT_TIMEOUT);
        return;
    }
}

uint8_t osal_r8(volatile void *b, uint32_t o) {
    const mock_sdhci_emmc_t *m = (const mock_sdhci_emmc_t *)(const void *)b;
    return (o < sizeof(m->regs)) ? m->regs[o] : 0u;
}

uint16_t osal_r16(volatile void *b, uint32_t o) {
    const mock_sdhci_emmc_t *m = (const mock_sdhci_emmc_t *)(const void *)b;
    return (o + 2u <= sizeof(m->regs)) ? rd_le16(&m->regs[o]) : 0u;
}

uint32_t osal_r32(volatile void *b, uint32_t o) {
    mock_sdhci_emmc_t *m = (mock_sdhci_emmc_t *)(void *)b;
    if (o == SDHCI_BUFFER) {
        uint32_t v = 0u;
        if (m->pio_pos + 4u <= m->pio_len) {
            v = rd_le32(&m->pio_buf[m->pio_pos]);
            m->pio_pos += 4u;
            if (m->pio_pos >= m->pio_len) {
                uint32_t st = rd_le32(&m->regs[SDHCI_INT_STATUS]);
                st &= ~SDHCI_INT_DATA_AVAIL;
                st |= SDHCI_INT_DATA_END;
                wr_le32(&m->regs[SDHCI_INT_STATUS], st);
                wr_le32(&m->regs[SDHCI_PRESENT_STATE],
                        rd_le32(&m->regs[SDHCI_PRESENT_STATE]) & ~SDHCI_DATA_AVAILABLE);
            }
        }
        return v;
    }
    return (o + 4u <= sizeof(m->regs)) ? rd_le32(&m->regs[o]) : 0u;
}

void osal_w8(volatile void *b, uint32_t o, uint8_t v) {
    mock_sdhci_emmc_t *m = (mock_sdhci_emmc_t *)(void *)b;
    if (o >= sizeof(m->regs)) return;

    if (o == SDHCI_SOFTWARE_RESET) {
        if (v & SDHCI_RESET_ALL) {
            m->reset_all_count++;
            mock_reset_host_regs(m);
        }
        if (v & SDHCI_RESET_DATA) {
            m->lingering_tuning_buf = 0;
            m->pio_pos = m->pio_len = 0u;
        }
        m->regs[SDHCI_SOFTWARE_RESET] = 0u;
        return;
    }
    m->regs[o] = v;
}

void osal_w16(volatile void *b, uint32_t o, uint16_t v) {
    mock_sdhci_emmc_t *m = (mock_sdhci_emmc_t *)(void *)b;
    if (o + 2u > sizeof(m->regs)) return;

    if (o == SDHCI_CLOCK_CONTROL) {
        uint16_t old_clk = rd_le16(&m->regs[SDHCI_CLOCK_CONTROL]);
        /* Detect unsafe direct clear of INT_EN while CARD_EN was still asserted */
        if ((old_clk & SDHCI_CLOCK_CARD_EN) && !(v & SDHCI_CLOCK_INT_EN)) {
            m->clock_glitch_seen = 1;
        }
        if (v & SDHCI_CLOCK_INT_EN) {
            uint32_t div = ((v >> SDHCI_DIVIDER_SHIFT) & SDHCI_DIV_MASK) |
                           (((v >> SDHCI_DIVIDER_HI_SHIFT) & 0x3u) << SDHCI_DIV_MASK_LEN);
            uint32_t base_mhz = (m->caps >> 8) & 0xFFu;
            uint32_t real_div = (div == 0u) ? 1u : (div * 2u);
            v |= SDHCI_CLOCK_INT_STABLE;
            m->host_clk_hz = (v & SDHCI_CLOCK_CARD_EN) ? ((base_mhz * 1000000u) / real_div) : 0u;
        } else {
            m->host_clk_hz = 0u;
        }
        wr_le16(&m->regs[o], v);
        return;
    }

    if (o == SDHCI_HOST_CONTROL2) {
        uint16_t old_c2 = rd_le16(&m->regs[SDHCI_HOST_CONTROL2]);
        uint16_t clk = rd_le16(&m->regs[SDHCI_CLOCK_CONTROL]);
        if (((old_c2 ^ v) & SDHCI_CTRL_UHS_MASK) != 0u && (clk & SDHCI_CLOCK_CARD_EN)) {
            m->clock_glitch_seen = 1;
        }
        wr_le16(&m->regs[o], v);
        return;
    }

    if (o == SDHCI_COMMAND) {
        wr_le16(&m->regs[o], v);
        mock_exec_cmd(m, v);
        return;
    }

    wr_le16(&m->regs[o], v);
}

void osal_w32(volatile void *b, uint32_t o, uint32_t v) {
    mock_sdhci_emmc_t *m = (mock_sdhci_emmc_t *)(void *)b;
    if (o + 4u > sizeof(m->regs)) return;

    if (o == SDHCI_INT_STATUS) {
        /* Write-1-to-clear */
        uint32_t cur = rd_le32(&m->regs[SDHCI_INT_STATUS]);
        wr_le32(&m->regs[SDHCI_INT_STATUS], cur & ~v);
        return;
    }

    if (o == SDHCI_INTEL_HS400_ES_REG && (v & SDHCI_INTEL_HS400_ES_BIT)) {
        m->es_ever_set = 1;
    }

    wr_le32(&m->regs[o], v);
}

static void setup_mock_emmc51(mock_sdhci_emmc_t *m, uint32_t caps1, uint8_t card_type, uint8_t strobe) {
    memset(m, 0, sizeof(*m));
    m->host_ver = SDHCI_SPEC_300;
    /* 200 MHz base clock (0xC8 << 8), 8-bit, ADMA2, HISPD, 1.8V + 3.3V */
    m->caps = (200u << 8) | SDHCI_CAN_DO_8BIT | SDHCI_CAN_DO_ADMA2 |
              SDHCI_CAN_DO_HISPD | SDHCI_CAN_VDD_180 | SDHCI_CAN_VDD_330;
    m->caps1 = caps1;

    m->ext_csd_rom[EXT_CSD_REV] = 8u; /* eMMC 5.1 */
    m->ext_csd_rom[EXT_CSD_CARD_TYPE] = card_type;
    m->ext_csd_rom[EXT_CSD_STROBE_SUPPORT] = strobe;
    m->ext_csd_rom[EXT_CSD_PWR_CL_52_195] = 0x32u;
    m->ext_csd_rom[EXT_CSD_PWR_CL_DDR_52_195] = 0x43u;
    m->ext_csd_rom[EXT_CSD_PWR_CL_200_195] = 0x64u;
    m->ext_csd_rom[EXT_CSD_PWR_CL_DDR_200_360] = 0x85u;
    m->ext_csd_rom[EXT_CSD_GENERIC_CMD6_TIME] = 5u;
    wr_le32(&m->ext_csd_rom[EXT_CSD_SEC_CNT], 122142720u); /* 58.2 GiB */
    wr_le32(&m->ext_csd_rom[EXT_CSD_CACHE_SIZE], 65536u);  /* 64 MiB cache */

    mock_reset_host_regs(m);
    mock_reset_card_to_idle(m);
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        exit(1); \
    } \
} while (0)

int main(void) {
    sdhci_host_t host;
    uint8_t full_type = (uint8_t)(EXT_CSD_CARD_TYPE_HS_26 | EXT_CSD_CARD_TYPE_HS_52 |
                                  EXT_CSD_CARD_TYPE_DDR_1_8V | EXT_CSD_CARD_TYPE_HS200_1_8V |
                                  EXT_CSD_CARD_TYPE_HS400_1_8V);
    uint32_t full_caps1 = SDHCI_SUPPORT_SDR50 | SDHCI_SUPPORT_SDR104 |
                          SDHCI_SUPPORT_DDR50 | SDHCI_SUPPORT_HS400;
    int rc;

    /* 1. Radxa X2L (Intel GLK 8086:31CC): standard HS400 via HS200 CMD21 tuning, NO HS400ES */
    setup_mock_emmc51(&g_mock, full_caps1, full_type, 1u);
    sdhci_host_setup(&host, &g_mock, SDHCI_QUIRK_INTEL_EMMC | SDHCI_QUIRK_ASYNC_DEFER_READY);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK, "GLK HS400 init failed");
    CHECK(host.timing == SDHCI_TIMING_MMC_HS400, "GLK expected SDHCI_TIMING_MMC_HS400");
    CHECK(host.enhanced_strobe == 0u && !g_mock.es_ever_set, "GLK must NOT enable HS400_ES");
    CHECK(host.bus_width == 8u && host.cur_clk_hz == 200000000u, "GLK expected 8-bit 200 MHz");
    CHECK(g_mock.card_tuned && g_mock.tuning_taps == 8u, "GLK expected 8 CMD21 tuning taps");
    CHECK(g_mock.card_power_class == 8u && host.ext_csd[EXT_CSD_POWER_CLASS] == 8u,
          "GLK expected HS400 8-bit Power Class 8");
    CHECK(host.use_auto_cmd23 == 1u, "GLK expected Auto-CMD23 enabled");
    CHECK(g_mock.card_cache_ctrl == 1u && host.ext_csd[EXT_CSD_CACHE_CTRL] == 1u, "GLK cache not enabled");
    CHECK(!g_mock.clock_glitch_seen, "GLK clock glitch detected during timing/clock transition");

    /* Verify multi-block sync + async ADMA2 uses Auto-CMD23, ignores stale RESPONSE[3],
     * and self-heals to Auto-CMD12 if SDHCI_INT_AUTO_CMD_ERR ever fires. */
    {
        sdhci_sg_entry_t sg = { 0x10002000u, 16u * 512u };
        int comp = 0, xst = -1;
        rc = sdhci_rw_adma_sg(&host, 0, 100u, 16u, &sg, 1u);
        CHECK(rc == SDHCI_OK && g_mock.acmd23_count == 1u && g_mock.last_acmd23_arg == 16u,
              "sync ADMA2 Auto-CMD23 failed");

        rc = sdhci_start_adma_sg(&host, 1, 200u, 16u, &sg, 1u);
        CHECK(rc == SDHCI_OK, "async ADMA2 Auto-CMD23 start failed");
        CHECK(sdhci_handle_irq(&host, &comp, &xst) == 1 && comp == 1 && xst == SDHCI_OK,
              "async ADMA2 Auto-CMD23 completion failed");
        CHECK(g_mock.acmd23_count == 2u && g_mock.acmd12_count == 0u,
              "expected 2 Auto-CMD23 transfers and 0 Auto-CMD12");

        g_mock.fault_acmd23_once = 1;
        rc = sdhci_rw_adma_sg(&host, 0, 300u, 16u, &sg, 1u);
        CHECK(rc == SDHCI_OK && host.use_auto_cmd23 == 0u && g_mock.acmd12_count == 1u,
              "expected self-healing fallback from Auto-CMD23 to Auto-CMD12");
    }
    sdhci_shutdown(&host);

    /* 2. LattePanda Iota / ADL-N (8086:54C4): direct HS400ES without CMD21 tuning */
    setup_mock_emmc51(&g_mock, full_caps1, full_type, 1u);
    sdhci_host_setup(&host, &g_mock,
                     SDHCI_QUIRK_INTEL_EMMC | SDHCI_QUIRK_INTEL_HS400_ES | SDHCI_QUIRK_ASYNC_DEFER_READY);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK, "ADL-N HS400ES init failed");
    CHECK(host.timing == SDHCI_TIMING_MMC_HS400 && host.enhanced_strobe == 1u, "ADL-N expected HS400ES");
    CHECK(g_mock.tuning_taps == 0u, "HS400ES must not run CMD21 tuning");
    CHECK(host.bus_width == 8u && host.cur_clk_hz == 200000000u, "ADL-N expected 8-bit 200 MHz");
    CHECK(!g_mock.clock_glitch_seen, "ADL-N clock glitch detected");
    sdhci_shutdown(&host);

    /* 3. HS200 standalone + pre-tuning CMD13 CRC mismatch tolerance */
    setup_mock_emmc51(&g_mock, SDHCI_SUPPORT_SDR104 | SDHCI_SUPPORT_DDR50,
                      (uint8_t)(full_type & ~EXT_CSD_CARD_TYPE_HS400_1_8V), 0u);
    g_mock.fault_hs200_pretune_crc = 1;
    sdhci_host_setup(&host, &g_mock, SDHCI_QUIRK_INTEL_EMMC);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK, "HS200 init failed");
    CHECK(host.timing == SDHCI_TIMING_MMC_HS200 && host.cur_clk_hz == 200000000u, "expected HS200 @ 200 MHz");
    CHECK(g_mock.card_power_class == 6u, "expected HS200 8-bit Power Class 6");
    CHECK(g_mock.card_tuned, "expected CMD21 tuning in HS200");
    sdhci_shutdown(&host);

    /* 4. DDR52 standalone (host/card without HS200) */
    setup_mock_emmc51(&g_mock, SDHCI_SUPPORT_DDR50,
                      (uint8_t)(EXT_CSD_CARD_TYPE_HS_26 | EXT_CSD_CARD_TYPE_HS_52 | EXT_CSD_CARD_TYPE_DDR_1_8V),
                      0u);
    sdhci_host_setup(&host, &g_mock, SDHCI_QUIRK_INTEL_EMMC);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK, "DDR52 init failed");
    CHECK(host.timing == SDHCI_TIMING_MMC_DDR52 && host.bus_width == 8u && host.cur_clk_hz == 50000000u,
          "expected 8-bit DDR52 @ 50 MHz");
    CHECK(g_mock.card_power_class == 4u, "expected DDR52 8-bit Power Class 4");
    sdhci_shutdown(&host);

    /* 5. Progressive clean-reset fallbacks */
    /* 5a. HS400ES fails -> falls back to tuned HS400 */
    setup_mock_emmc51(&g_mock, full_caps1, full_type, 1u);
    g_mock.fault_hs400es = 1;
    sdhci_host_setup(&host, &g_mock, SDHCI_QUIRK_INTEL_EMMC | SDHCI_QUIRK_INTEL_HS400_ES);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK && host.timing == SDHCI_TIMING_MMC_HS400 && host.enhanced_strobe == 0u,
          "expected fallback from HS400ES to tuned HS400");
    CHECK(g_mock.reset_all_count == 2u && g_mock.cmd0_count == 2u, "expected clean reset retry");
    sdhci_shutdown(&host);

    /* 5b. HS400 fails -> falls back to HS200 */
    setup_mock_emmc51(&g_mock, full_caps1, full_type, 1u);
    g_mock.fault_hs400 = 1;
    sdhci_host_setup(&host, &g_mock, SDHCI_QUIRK_INTEL_EMMC);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK && host.timing == SDHCI_TIMING_MMC_HS200 && host.cur_clk_hz == 200000000u,
          "expected fallback from HS400 to HS200");
    sdhci_shutdown(&host);

    /* 5c. HS200 CMD21 tuning fails -> falls back to DDR52 */
    setup_mock_emmc51(&g_mock, full_caps1, full_type, 1u);
    g_mock.fault_hs200_tuning = 1;
    sdhci_host_setup(&host, &g_mock, SDHCI_QUIRK_INTEL_EMMC);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK && host.timing == SDHCI_TIMING_MMC_DDR52 && host.cur_clk_hz == 50000000u,
          "expected fallback from HS200 tuning failure to DDR52");
    sdhci_shutdown(&host);

    /* 5d. HS200 tuning + DDR52 both fail -> falls back to 8-bit HS52 SDR (50 MHz) */
    setup_mock_emmc51(&g_mock, full_caps1, full_type, 1u);
    g_mock.fault_hs200_tuning = 1;
    g_mock.fault_ddr52 = 1;
    sdhci_host_setup(&host, &g_mock, SDHCI_QUIRK_INTEL_EMMC);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK && host.timing == SDHCI_TIMING_MMC_HS &&
          host.bus_width == 8u && host.cur_clk_hz == 50000000u,
          "expected fallback to 8-bit HS52 SDR");
    sdhci_shutdown(&host);

    /* 5e. All high-speed modes fail -> falls back cleanly to 8-bit 25 MHz Legacy SDR */
    setup_mock_emmc51(&g_mock, full_caps1, full_type, 1u);
    g_mock.fault_hs200_tuning = 1;
    g_mock.fault_ddr52 = 1;
    g_mock.fault_hs = 1;
    sdhci_host_setup(&host, &g_mock, SDHCI_QUIRK_INTEL_EMMC);
    rc = sdhci_init(&host);
    CHECK(rc == SDHCI_OK && host.timing == SDHCI_TIMING_LEGACY &&
          host.bus_width == 8u && host.cur_clk_hz == 25000000u,
          "expected fallback to 8-bit 25 MHz Legacy SDR");
    sdhci_shutdown(&host);

    printf("test_sdhci_hs: ALL TESTS PASSED\n");
    return 0;
}
