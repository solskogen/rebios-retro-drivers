/*
 * sdhci_core.c - Portable SDHCI + eMMC 4.x/5.x Host Controller Core
 *
 * Ported from Linux v6.12 (GPL-2.0):
 *   - drivers/mmc/host/sdhci.c
 *   - drivers/mmc/host/sdhci-pci-core.c (Intel GLK/ADL-N eMMC handling)
 *   - drivers/mmc/core/mmc.c
 *
 * No OS headers, no locking, no floating point, no 64-bit division.
 */
#include "sdhci_core.h"

#define SDHCI_MAX_DIV_SPEC_200      256u
#define SDHCI_MAX_DIV_SPEC_300      2046u

#define SDHCI_INTEL_PWR_RETRY_CNT   20u
#define SDHCI_INTEL_PWR_RETRY_US    100u

#define SDHCI_IO_RETRIES            3u

/* ---- Internal MMIO Helpers ---------------------------------------------- */

static inline uint8_t  r8 (sdhci_host_t *h, uint32_t o) { return osal_r8 (h->mmio, o); }
static inline uint16_t r16(sdhci_host_t *h, uint32_t o) { return osal_r16(h->mmio, o); }
static inline uint32_t r32(sdhci_host_t *h, uint32_t o) { return osal_r32(h->mmio, o); }
static inline void     w8 (sdhci_host_t *h, uint32_t o, uint8_t  v) { osal_w8 (h->mmio, o, v); }
static inline void     w16(sdhci_host_t *h, uint32_t o, uint16_t v) { osal_w16(h->mmio, o, v); }
static inline void     w32(sdhci_host_t *h, uint32_t o, uint32_t v) { osal_w32(h->mmio, o, v); }

/* ---- Low-Level Controller Operations ------------------------------------ */

static int sdhci_reset(sdhci_host_t *h, uint8_t mask) {
    uint32_t timeout = 10000u; /* 100 ms */
    w8(h, SDHCI_SOFTWARE_RESET, mask);
    while ((r8(h, SDHCI_SOFTWARE_RESET) & mask) != 0u) {
        if (timeout-- == 0u) {
            osal_log("sdhci: reset 0x%02x timed out\n", mask);
            return SDHCI_ERR_TIMEOUT;
        }
        osal_udelay(10u);
    }
    return SDHCI_OK;
}

static void sdhci_set_power(sdhci_host_t *h, uint8_t pwr) {
    /*
     * From Linux sdhci_intel_set_power() (drivers/mmc/host/sdhci-pci-core.c):
     * Full software reset may not drop bus power left on by UEFI. Power off
     * explicitly first, wait >= 10 ms, then power on and retry up to 2 ms
     * until SDHCI_POWER_ON latches.
     */
    w8(h, SDHCI_POWER_CONTROL, 0u);
    osal_mdelay(10u);

    if (pwr == 0u) {
        return;
    }

    w8(h, SDHCI_POWER_CONTROL, pwr);
    w8(h, SDHCI_POWER_CONTROL, (uint8_t)(pwr | SDHCI_POWER_ON));

    if (h->quirks & SDHCI_QUIRK_INTEL_EMMC) {
        uint32_t i;
        for (i = 0u; i < SDHCI_INTEL_PWR_RETRY_CNT; i++) {
            uint8_t reg = r8(h, SDHCI_POWER_CONTROL);
            if (reg & SDHCI_POWER_ON) {
                break;
            }
            osal_udelay(SDHCI_INTEL_PWR_RETRY_US);
            w8(h, SDHCI_POWER_CONTROL, (uint8_t)(pwr | SDHCI_POWER_ON));
        }
    }
    osal_mdelay(2u);
}

static int sdhci_set_clock(sdhci_host_t *h, uint32_t target_hz) {
    uint32_t base = h->base_clk_hz;
    uint32_t real_div = 1u;
    uint32_t div = 0u;
    uint16_t clk = 0u;
    uint16_t cur_clk;
    uint32_t timeout;

    /* Stop card clock separately before disabling internal clock to avoid
     * glitches on the CLK line (Linux sdhci_intel_set_clock). */
    cur_clk = r16(h, SDHCI_CLOCK_CONTROL);
    if (cur_clk & SDHCI_CLOCK_CARD_EN) {
        w16(h, SDHCI_CLOCK_CONTROL, (uint16_t)(cur_clk & (uint16_t)~SDHCI_CLOCK_CARD_EN));
    }
    w16(h, SDHCI_CLOCK_CONTROL, 0u);
    if (target_hz == 0u) {
        h->cur_clk_hz = 0u;
        return SDHCI_OK;
    }

    if (base == 0u) {
        base = 200000000u; /* Safe default for ADL-N */
    }

    /*
     * Ported from Linux sdhci_calc_clk() (drivers/mmc/host/sdhci.c).
     * Uses 32-bit unsigned division only (no 64-bit division).
     */
    if (h->spec_version >= SDHCI_SPEC_300) {
        if (base <= target_hz) {
            real_div = 1u;
        } else {
            for (real_div = 2u; real_div < SDHCI_MAX_DIV_SPEC_300; real_div += 2u) {
                if ((base / real_div) <= target_hz) {
                    break;
                }
            }
        }
        div = real_div >> 1;
    } else {
        for (real_div = 1u; real_div < SDHCI_MAX_DIV_SPEC_200; real_div <<= 1) {
            if ((base / real_div) <= target_hz) {
                break;
            }
        }
        div = real_div >> 1;
    }

    h->cur_clk_hz = base / real_div;

    clk = (uint16_t)(((div & SDHCI_DIV_MASK) << SDHCI_DIVIDER_SHIFT) |
                     (((div & SDHCI_DIV_HI_MASK) >> SDHCI_DIV_MASK_LEN) << SDHCI_DIVIDER_HI_SHIFT) |
                     SDHCI_CLOCK_INT_EN);
    w16(h, SDHCI_CLOCK_CONTROL, clk);

    /* Wait up to 150 ms for internal clock to stabilize */
    timeout = 15000u;
    while ((r16(h, SDHCI_CLOCK_CONTROL) & SDHCI_CLOCK_INT_STABLE) == 0u) {
        if (timeout-- == 0u) {
            osal_log("sdhci: internal clock failed to stabilize (div=%u)\n", div);
            return SDHCI_ERR_TIMEOUT;
        }
        osal_udelay(10u);
    }

    clk |= SDHCI_CLOCK_CARD_EN;
    w16(h, SDHCI_CLOCK_CONTROL, clk);
    osal_udelay(100u);
    return SDHCI_OK;
}

static void sdhci_set_bus_width_reg(sdhci_host_t *h, uint8_t width) {
    uint8_t ctrl = r8(h, SDHCI_HOST_CONTROL);
    ctrl &= (uint8_t)~(SDHCI_CTRL_4BITBUS | SDHCI_CTRL_8BITBUS);
    if (width == 8u) {
        ctrl |= SDHCI_CTRL_8BITBUS;
    } else if (width == 4u) {
        ctrl |= SDHCI_CTRL_4BITBUS;
    }
    w8(h, SDHCI_HOST_CONTROL, ctrl);
    h->bus_width = width;
}

static void sdhci_set_host_timing(sdhci_host_t *h, uint8_t timing) {
    uint8_t ctrl = r8(h, SDHCI_HOST_CONTROL);
    uint16_t clk = 0u;

    if (timing != SDHCI_TIMING_LEGACY && (h->caps & SDHCI_CAN_DO_HISPD)) {
        ctrl |= SDHCI_CTRL_HISPD;
    } else {
        ctrl &= (uint8_t)~SDHCI_CTRL_HISPD;
    }

    if (h->spec_version >= SDHCI_SPEC_300) {
        uint16_t ctrl2;

        /* Gate card clock while changing HISPD / UHS signaling muxes (SDHCI v3.00) */
        clk = r16(h, SDHCI_CLOCK_CONTROL);
        if (clk & SDHCI_CLOCK_CARD_EN) {
            w16(h, SDHCI_CLOCK_CONTROL, (uint16_t)(clk & (uint16_t)~SDHCI_CLOCK_CARD_EN));
        }

        w8(h, SDHCI_HOST_CONTROL, ctrl);

        /*
         * Ported from Linux sdhci_set_ios() + sdhci_set_uhs_signaling() +
         * sdhci_intel_set_uhs_signaling():
         *   - Preserve VDD_180 and TUNED_CLK (needed across HS200 -> HS -> HS400)
         *   - Never enable PRESET_VAL_EN (broken on Intel eMMC)
         *   - Intel controllers map MMC_HS / SD_HS to UHS_SDR25
         */
        ctrl2 = r16(h, SDHCI_HOST_CONTROL2);
        ctrl2 &= (uint16_t)~(SDHCI_CTRL_UHS_MASK | SDHCI_CTRL_DRV_TYPE_MASK |
                             SDHCI_CTRL_PRESET_VAL_EN);
        ctrl2 |= SDHCI_CTRL_DRV_TYPE_B;

        if (timing == SDHCI_TIMING_MMC_HS400) {
            ctrl2 |= SDHCI_CTRL_HS400;
        } else if (timing == SDHCI_TIMING_MMC_HS200) {
            ctrl2 |= SDHCI_CTRL_UHS_SDR104;
        } else if (timing == SDHCI_TIMING_MMC_DDR52) {
            ctrl2 |= SDHCI_CTRL_UHS_DDR50;
        } else if (timing == SDHCI_TIMING_MMC_HS) {
            if (h->quirks & SDHCI_QUIRK_INTEL_EMMC) {
                ctrl2 |= SDHCI_CTRL_UHS_SDR25;
            } else {
                ctrl2 |= SDHCI_CTRL_UHS_SDR12;
            }
        } else {
            ctrl2 |= SDHCI_CTRL_UHS_SDR12;
        }
        w16(h, SDHCI_HOST_CONTROL2, ctrl2);

        if (clk & SDHCI_CLOCK_CARD_EN) {
            w16(h, SDHCI_CLOCK_CONTROL, clk);
        }
    } else {
        w8(h, SDHCI_HOST_CONTROL, ctrl);
    }

    h->timing = timing;
    h->high_speed = (timing != SDHCI_TIMING_LEGACY) ? 1u : 0u;
}

static void sdhci_intel_set_enhanced_strobe(sdhci_host_t *h, int enable) {
    if (h->quirks & SDHCI_QUIRK_INTEL_EMMC) {
        uint32_t val = r32(h, SDHCI_INTEL_HS400_ES_REG);
        if (enable) {
            val |= SDHCI_INTEL_HS400_ES_BIT;
        } else {
            val &= ~SDHCI_INTEL_HS400_ES_BIT;
        }
        w32(h, SDHCI_INTEL_HS400_ES_REG, val);
    }
    h->enhanced_strobe = enable ? 1u : 0u;
}

static void sdhci_select_dma_mode(sdhci_host_t *h, int adma32) {
    uint8_t ctrl = r8(h, SDHCI_HOST_CONTROL);
    ctrl &= (uint8_t)~SDHCI_CTRL_DMA_MASK;
    if (adma32) {
        ctrl |= SDHCI_CTRL_ADMA32;
    }
    w8(h, SDHCI_HOST_CONTROL, ctrl);
}

static int sdhci_wait_inhibit(sdhci_host_t *h, uint32_t mask, uint32_t timeout_ms) {
    uint32_t loops = timeout_ms * 100u; /* 10 us per iteration */
    if (loops == 0u) loops = 100u;
    while ((r32(h, SDHCI_PRESENT_STATE) & mask) != 0u) {
        if (loops-- == 0u) {
            return SDHCI_ERR_TIMEOUT;
        }
        osal_udelay(10u);
    }
    return SDHCI_OK;
}

static void sdhci_read_rsp_136(sdhci_host_t *h, uint32_t resp[4]) {
    uint32_t i;
    /* Ported from Linux sdhci_read_rsp_136(): shift left 8 to restore CRC-stripped bits */
    for (i = 0u; i < 4u; i++) {
        resp[i] = r32(h, SDHCI_RESPONSE + (3u - i) * 4u);
    }
    for (i = 0u; i < 4u; i++) {
        resp[i] <<= 8;
        if (i != 3u) {
            resp[i] |= (resp[i + 1u] >> 24);
        }
    }
}

/*
 * Send a synchronous command (with optional R1b busy wait).
 * For data commands, caller sets up DMA/PIO and handles data phase after return.
 */
static int sdhci_send_cmd_sync(sdhci_host_t *h,
                               uint8_t cmd_idx,
                               uint32_t arg,
                               uint8_t flags,
                               uint16_t xfer_mode,
                               uint16_t block_count,
                               uint32_t *resp_out,
                               uint32_t busy_timeout_ms)
{
    uint32_t inhibit = SDHCI_CMD_INHIBIT;
    uint32_t st;
    uint32_t loops;
    int rc;

    if ((flags & SDHCI_CMD_DATA) ||
        ((flags & 0x03u) == SDHCI_CMD_RESP_SHORT_BUSY && cmd_idx != MMC_STOP_TRANSMISSION)) {
        inhibit |= SDHCI_DATA_INHIBIT;
    }

    rc = sdhci_wait_inhibit(h, inhibit, 500u);
    if (rc != SDHCI_OK) {
        osal_log("sdhci: CMD%u inhibit timeout (pstate=0x%08x)\n",
                 cmd_idx, r32(h, SDHCI_PRESENT_STATE));
        sdhci_reset(h, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
        return SDHCI_ERR_TIMEOUT;
    }

    /* Clear all pending status bits */
    w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);

    if (flags & SDHCI_CMD_DATA) {
        if (xfer_mode & SDHCI_TRNS_AUTO_CMD23) {
            w32(h, SDHCI_ARGUMENT2, (uint32_t)block_count);
        }
        w16(h, SDHCI_BLOCK_SIZE, SDHCI_MAKE_BLKSZ(7u, SDHCI_SECTOR_SIZE));
        w16(h, SDHCI_BLOCK_COUNT, block_count);
        w16(h, SDHCI_TRANSFER_MODE, xfer_mode);
    } else {
        w16(h, SDHCI_TRANSFER_MODE, 0u);
    }

    w32(h, SDHCI_ARGUMENT, arg);
    w16(h, SDHCI_COMMAND, SDHCI_MAKE_CMD(cmd_idx, flags));

    /* Wait for CMD_COMPLETE (up to 500 ms) */
    loops = 100000u; /* 100000 * 5 us = 500 ms */
    for (;;) {
        st = r32(h, SDHCI_INT_STATUS);
        if (st & SDHCI_INT_ERROR) {
            h->last_int_status = st;
            w32(h, SDHCI_INT_STATUS, st);
            sdhci_reset(h, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
            return SDHCI_ERR_CMD;
        }
        if (st & SDHCI_INT_RESPONSE) {
            w32(h, SDHCI_INT_STATUS, SDHCI_INT_RESPONSE);
            break;
        }
        if (loops-- == 0u) {
            sdhci_reset(h, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
            return SDHCI_ERR_TIMEOUT;
        }
        osal_udelay(5u);
    }

    if (resp_out) {
        if ((flags & 0x03u) == SDHCI_CMD_RESP_LONG) {
            sdhci_read_rsp_136(h, resp_out);
        } else {
            resp_out[0] = r32(h, SDHCI_RESPONSE);
        }
    }

    /* Wait for R1b busy clear (TRANSFER_COMPLETE) on non-data busy commands */
    if (!(flags & SDHCI_CMD_DATA) && ((flags & 0x03u) == SDHCI_CMD_RESP_SHORT_BUSY)) {
        uint32_t ms = busy_timeout_ms ? busy_timeout_ms : 500u;
        loops = ms * 200u; /* 5 us per iteration */
        for (;;) {
            st = r32(h, SDHCI_INT_STATUS);
            if (st & SDHCI_INT_ERROR) {
                h->last_int_status = st;
                w32(h, SDHCI_INT_STATUS, st);
                sdhci_reset(h, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
                return SDHCI_ERR_CMD;
            }
            if (st & SDHCI_INT_DATA_END) {
                w32(h, SDHCI_INT_STATUS, SDHCI_INT_DATA_END);
                break;
            }
            if (loops-- == 0u) {
                /* Fallback check: if DAT0 is high and not data-inhibited, card isn't busy */
                uint32_t ps = r32(h, SDHCI_PRESENT_STATE);
                if ((ps & SDHCI_DATA_INHIBIT) == 0u && (ps & SDHCI_DATA_0_LVL_MASK) != 0u) {
                    break;
                }
                sdhci_reset(h, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
                return SDHCI_ERR_TIMEOUT;
            }
            osal_udelay(5u);
        }
    }

    return SDHCI_OK;
}

/* ---- Card Status & Error Recovery --------------------------------------- */

/* If a controller/card (e.g. QEMU's emulated eMMC on CMD25) accepts Auto-CMD23
 * but leaves the card in RCV/DATA state after TRANSFER_COMPLETE, send CMD12 to
 * close the transfer cleanly without data loss and fall back to Auto-CMD12. */
static int sdhci_finish_unstopped_acmd23(sdhci_host_t *h) {
    uint32_t resp[4] = { 0 };
    h->use_auto_cmd23 = 0u;
    return sdhci_send_cmd_sync(h, MMC_STOP_TRANSMISSION, 0u,
                               SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                               0u, 0u, resp, 500u);
}

int sdhci_poll_card_ready_once(sdhci_host_t *h) {
    uint32_t ps;
    uint32_t st;
    uint32_t r1;
    uint32_t dat0_loops = 30u; /* Wait up to 150 us for short DAT0 busy pulse */
    uint32_t loops = 40u;      /* 200 us max for CMD13 response */

    if (!h || !h->mmio || !h->card_ready) {
        return SDHCI_ERR_PARAM;
    }
    for (;;) {
        ps = r32(h, SDHCI_PRESENT_STATE);
        if ((ps & SDHCI_CMD_INHIBIT) == 0u && (ps & SDHCI_DATA_0_LVL_MASK) != 0u) {
            break;
        }
        if (dat0_loops-- == 0u) {
            break;
        }
        osal_udelay(5u);
    }
    if (ps & SDHCI_CMD_INHIBIT) {
        return 0;
    }

    w32(h, SDHCI_SIGNAL_ENABLE, 0u);
    w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
    w16(h, SDHCI_TRANSFER_MODE, 0u);
    w32(h, SDHCI_ARGUMENT, (uint32_t)h->rca << 16);
    w16(h, SDHCI_COMMAND,
        SDHCI_MAKE_CMD(MMC_SEND_STATUS,
                       SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX));

    for (;;) {
        st = r32(h, SDHCI_INT_STATUS);
        if (st & SDHCI_INT_ERROR) {
            h->last_int_status = st;
            w32(h, SDHCI_INT_STATUS, st);
            return SDHCI_ERR_CMD;
        }
        if (st & SDHCI_INT_RESPONSE) {
            w32(h, SDHCI_INT_STATUS, SDHCI_INT_RESPONSE);
            break;
        }
        if (loops-- == 0u) {
            return SDHCI_ERR_TIMEOUT;
        }
        osal_udelay(5u);
    }

    r1 = r32(h, SDHCI_RESPONSE);
    h->last_r1_status = r1;
    if (r1 & (MMC_R1_STATUS_ERR_MASK | MMC_R1_SWITCH_ERROR)) {
        return SDHCI_ERR_CARD;
    }
    if (h->use_auto_cmd23 &&
        (MMC_R1_CURRENT_STATE(r1) == MMC_R1_STATE_RCV ||
         MMC_R1_CURRENT_STATE(r1) == MMC_R1_STATE_DATA)) {
        if (sdhci_finish_unstopped_acmd23(h) != SDHCI_OK) {
            return SDHCI_ERR_CMD;
        }
        return 0;
    }
    if ((r1 & MMC_R1_READY_FOR_DATA) &&
        MMC_R1_CURRENT_STATE(r1) == MMC_R1_STATE_TRAN) {
        return 1;
    }
    return 0;
}

int sdhci_wait_card_ready(sdhci_host_t *h, uint32_t timeout_ms) {
    uint32_t elapsed_us = 0u;
    uint32_t limit_us = (timeout_ms ? timeout_ms : 500u) * 1000u;
    uint32_t resp[4] = { 0 };

    for (;;) {
        int rc = sdhci_send_cmd_sync(h, MMC_SEND_STATUS, (uint32_t)h->rca << 16,
                                     SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                     0u, 0u, resp, 0u);
        if (rc != SDHCI_OK) {
            return rc;
        }
        h->last_r1_status = resp[0];

        if (resp[0] & (MMC_R1_STATUS_ERR_MASK | MMC_R1_SWITCH_ERROR)) {
            osal_log("sdhci: CMD13 card error status=0x%08x\n", resp[0]);
            return SDHCI_ERR_CARD;
        }

        if (h->use_auto_cmd23 &&
            (MMC_R1_CURRENT_STATE(resp[0]) == MMC_R1_STATE_RCV ||
             MMC_R1_CURRENT_STATE(resp[0]) == MMC_R1_STATE_DATA)) {
            rc = sdhci_finish_unstopped_acmd23(h);
            if (rc != SDHCI_OK) {
                return rc;
            }
            continue;
        }

        if ((resp[0] & MMC_R1_READY_FOR_DATA) &&
            MMC_R1_CURRENT_STATE(resp[0]) == MMC_R1_STATE_TRAN) {
            return SDHCI_OK;
        }

        if (elapsed_us >= limit_us) {
            osal_log("sdhci: CMD13 ready timeout (status=0x%08x)\n", resp[0]);
            return SDHCI_ERR_TIMEOUT;
        }
        osal_udelay(100u);
        elapsed_us += 100u;
    }
}

static void sdhci_recover_error(sdhci_host_t *h) {
    uint32_t resp[4] = { 0 };
    uint32_t state;

    w32(h, SDHCI_SIGNAL_ENABLE, 0u);
    sdhci_reset(h, SDHCI_RESET_CMD);
    sdhci_reset(h, SDHCI_RESET_DATA);
    w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);

    if (!h->card_ready) {
        return;
    }

    /* Check if card is stuck in DATA or RCV state and abort with CMD12 */
    if (sdhci_send_cmd_sync(h, MMC_SEND_STATUS, (uint32_t)h->rca << 16,
                            SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                            0u, 0u, resp, 0u) == SDHCI_OK) {
        state = MMC_R1_CURRENT_STATE(resp[0]);
        if (state == MMC_R1_STATE_DATA || state == MMC_R1_STATE_RCV) {
            h->use_auto_cmd23 = 0u;
            (void)sdhci_send_cmd_sync(h, MMC_STOP_TRANSMISSION, 0u,
                                      SDHCI_CMD_ABORTCMD | SDHCI_CMD_RESP_SHORT_BUSY |
                                      SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                      0u, 0u, resp, 500u);
            sdhci_reset(h, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
            w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
        }
    }

    (void)sdhci_wait_card_ready(h, 500u);
}

/* ---- PIO Data Transfer Helpers ------------------------------------------ */

static int sdhci_pio_data_phase(sdhci_host_t *h, int is_write, uint8_t *buf, uint16_t blocks) {
    uint16_t b;
    uint32_t wait_bit = is_write ? SDHCI_INT_SPACE_AVAIL : SDHCI_INT_DATA_AVAIL;
    uint32_t pstate_bit = is_write ? SDHCI_SPACE_AVAILABLE : SDHCI_DATA_AVAILABLE;
    uint32_t loops;
    uint32_t st;

    for (b = 0u; b < blocks; b++) {
        uint32_t w;
        loops = 200000u; /* 1 s */
        for (;;) {
            st = r32(h, SDHCI_INT_STATUS);
            if (st & SDHCI_INT_ERROR) {
                h->last_int_status = st;
                w32(h, SDHCI_INT_STATUS, st);
                return SDHCI_ERR_DATA;
            }
            if ((st & wait_bit) || (r32(h, SDHCI_PRESENT_STATE) & pstate_bit)) {
                if (st & wait_bit) {
                    w32(h, SDHCI_INT_STATUS, wait_bit);
                }
                break;
            }
            if (loops-- == 0u) {
                return SDHCI_ERR_TIMEOUT;
            }
            osal_udelay(5u);
        }

        if (((uintptr_t)buf & 3u) == 0u) {
            uint32_t *p32 = (uint32_t *)buf;
            if (is_write) {
                for (w = 0u; w < SDHCI_SECTOR_SIZE / 4u; w++) {
                    w32(h, SDHCI_BUFFER, p32[w]);
                }
            } else {
                for (w = 0u; w < SDHCI_SECTOR_SIZE / 4u; w++) {
                    p32[w] = r32(h, SDHCI_BUFFER);
                }
            }
            buf += SDHCI_SECTOR_SIZE;
        } else {
            /* Safe unaligned path */
            for (w = 0u; w < SDHCI_SECTOR_SIZE / 4u; w++) {
                uint32_t v;
                if (is_write) {
                    memcpy(&v, buf, 4u);
                    w32(h, SDHCI_BUFFER, v);
                } else {
                    v = r32(h, SDHCI_BUFFER);
                    memcpy(buf, &v, 4u);
                }
                buf += 4u;
            }
        }
    }

    /* Wait for TRANSFER_COMPLETE */
    loops = 400000u; /* 2 s */
    for (;;) {
        st = r32(h, SDHCI_INT_STATUS);
        if (st & SDHCI_INT_ERROR) {
            h->last_int_status = st;
            w32(h, SDHCI_INT_STATUS, st);
            return SDHCI_ERR_DATA;
        }
        if (st & SDHCI_INT_DATA_END) {
            w32(h, SDHCI_INT_STATUS, SDHCI_INT_DATA_END);
            return SDHCI_OK;
        }
        if (loops-- == 0u) {
            return SDHCI_ERR_TIMEOUT;
        }
        osal_udelay(5u);
    }
}

/* ---- eMMC CMD6 SWITCH & EXT_CSD Helpers --------------------------------- */

static int sdhci_read_ext_csd(sdhci_host_t *h, uint8_t out[512]) {
    uint32_t resp[4] = { 0 };
    int rc;

    sdhci_select_dma_mode(h, 0);
    rc = sdhci_send_cmd_sync(h, MMC_SEND_EXT_CSD, 0u,
                             SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX | SDHCI_CMD_DATA,
                             SDHCI_TRNS_READ, 1u, resp, 0u);
    if (rc != SDHCI_OK) {
        return rc;
    }
    rc = sdhci_pio_data_phase(h, 0, out, 1u);
    if (rc != SDHCI_OK) {
        sdhci_reset(h, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
    }
    return rc;
}

static int sdhci_mmc_switch_no_stat(sdhci_host_t *h, uint8_t index, uint8_t value,
                                    uint32_t timeout_ms)
{
    uint32_t arg = ((uint32_t)MMC_SWITCH_MODE_WRITE_BYTE << 24) |
                   ((uint32_t)index << 16) |
                   ((uint32_t)value << 8);
    uint32_t resp[4] = { 0 };
    uint32_t tmo = timeout_ms ? timeout_ms : 500u;
    int rc;

    rc = sdhci_send_cmd_sync(h, MMC_SWITCH, arg,
                             SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                             0u, 0u, resp, tmo);
    if (rc != SDHCI_OK) {
        return rc;
    }
    if (resp[0] & (MMC_R1_STATUS_ERR_MASK | MMC_R1_SWITCH_ERROR)) {
        h->last_r1_status = resp[0];
        return SDHCI_ERR_CARD;
    }
    return SDHCI_OK;
}

static int sdhci_mmc_switch_status(sdhci_host_t *h, uint32_t timeout_ms, int ignore_crc) {
    int rc = sdhci_wait_card_ready(h, timeout_ms ? timeout_ms : 500u);
    if (rc != SDHCI_OK && ignore_crc && rc == SDHCI_ERR_CMD &&
        (h->last_int_status & SDHCI_INT_CRC) != 0u &&
        (h->last_int_status & SDHCI_INT_TIMEOUT) == 0u) {
        /* Linux mmc_select_hs200(): pre-tuning CMD13 response CRC mismatch is non-fatal;
         * subsequent CMD21 tuning and EXT_CSD read verify actual link health. */
        return SDHCI_OK;
    }
    return rc;
}

static int sdhci_mmc_switch(sdhci_host_t *h, uint8_t index, uint8_t value, uint32_t timeout_ms) {
    uint32_t tmo = timeout_ms ? timeout_ms : 500u;
    int rc = sdhci_mmc_switch_no_stat(h, index, value, tmo);
    if (rc != SDHCI_OK) {
        return rc;
    }
    return sdhci_mmc_switch_status(h, tmo, 0);
}

static void sdhci_reset_tuning(sdhci_host_t *h) {
    if (h->spec_version >= SDHCI_SPEC_300) {
        uint16_t ctrl2 = r16(h, SDHCI_HOST_CONTROL2);
        ctrl2 &= (uint16_t)~(SDHCI_CTRL_TUNED_CLK | SDHCI_CTRL_EXEC_TUNING);
        w16(h, SDHCI_HOST_CONTROL2, ctrl2);
    }
}

/*
 * Ported from Linux sdhci_start_tuning() + sdhci_send_tuning() +
 * __sdhci_execute_tuning() (sdhci.c) and intel_execute_tuning() (sdhci-pci-core.c).
 */
static int sdhci_execute_tuning(sdhci_host_t *h, uint8_t opcode) {
    uint16_t ctrl2;
    uint16_t blk_sz;
    uint32_t i;

    if (h->spec_version < SDHCI_SPEC_300) {
        return SDHCI_ERR_PARAM;
    }

    sdhci_select_dma_mode(h, 0);
    sdhci_reset_tuning(h);

    ctrl2 = r16(h, SDHCI_HOST_CONTROL2);
    ctrl2 |= SDHCI_CTRL_EXEC_TUNING;
    w16(h, SDHCI_HOST_CONTROL2, ctrl2);

    /* Per SDHCI v3.00 spec, ONLY enable Buffer Read Ready during hardware tuning */
    w32(h, SDHCI_INT_ENABLE, SDHCI_INT_DATA_AVAIL);
    w32(h, SDHCI_SIGNAL_ENABLE, 0u);

    blk_sz = (opcode == MMC_SEND_TUNING_BLOCK_HS200 && h->bus_width == 8u) ? 128u : 64u;

    for (i = 0u; i < SDHCI_MAX_TUNING_LOOP; i++) {
        uint32_t loops = 10000u; /* 50 ms */
        int got_buf = 0;

        if (sdhci_wait_inhibit(h, SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT, 50u) != SDHCI_OK) {
            break;
        }

        w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
        w16(h, SDHCI_BLOCK_SIZE, SDHCI_MAKE_BLKSZ(7u, blk_sz));
        w16(h, SDHCI_TRANSFER_MODE, SDHCI_TRNS_READ);
        w32(h, SDHCI_ARGUMENT, 0u);
        w16(h, SDHCI_COMMAND,
            SDHCI_MAKE_CMD(opcode,
                           SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC |
                           SDHCI_CMD_INDEX | SDHCI_CMD_DATA));

        while (loops-- > 0u) {
            uint32_t st = r32(h, SDHCI_INT_STATUS);
            if (st & SDHCI_INT_DATA_AVAIL) {
                w32(h, SDHCI_INT_STATUS, SDHCI_INT_DATA_AVAIL);
                got_buf = 1;
                break;
            }
            osal_udelay(5u);
        }
        if (!got_buf) {
            break;
        }

        ctrl2 = r16(h, SDHCI_HOST_CONTROL2);
        if ((ctrl2 & SDHCI_CTRL_EXEC_TUNING) == 0u) {
            w32(h, SDHCI_INT_ENABLE, SDHCI_INT_ENABLE_MASK);
            w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
            if (ctrl2 & SDHCI_CTRL_TUNED_CLK) {
                /* Intel GLK/ADL-N quirk (intel_execute_tuning): clear lingering
                 * Buffer Read Enable state via DATA line reset after tuning locks. */
                if (h->quirks & SDHCI_QUIRK_INTEL_EMMC) {
                    (void)sdhci_reset(h, SDHCI_RESET_DATA);
                    w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
                }
                return SDHCI_OK;
            }
            break;
        }
    }

    osal_log("sdhci: CMD%u tuning failed after %u taps\n", (unsigned)opcode, i);
    sdhci_reset_tuning(h);
    (void)sdhci_reset(h, SDHCI_RESET_CMD | SDHCI_RESET_DATA);
    w32(h, SDHCI_INT_ENABLE, SDHCI_INT_ENABLE_MASK);
    w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
    return SDHCI_ERR_DATA;
}

static uint32_t sdhci_csd_sector_count(const uint32_t csd[4]) {
    /*
     * Standard MMC CSD capacity (for <= 2 GiB cards where EXT_CSD SEC_COUNT == 0):
     *   READ_BL_LEN = CSD[83:80]  -> (csd[1] >> 16) & 0xF
     *   C_SIZE      = CSD[73:62]  -> ((csd[1] & 0x3FF) << 2) | (csd[2] >> 30)
     *   C_SIZE_MULT = CSD[49:47]  -> (csd[2] >> 15) & 0x7
     *   bytes = (C_SIZE + 1) << (C_SIZE_MULT + 2 + READ_BL_LEN)
     *   sectors = (C_SIZE + 1) << (C_SIZE_MULT + 2 + READ_BL_LEN - 9)
     */
    uint32_t read_bl_len = (csd[1] >> 16) & 0x0Fu;
    uint32_t c_size = ((csd[1] & 0x3FFu) << 2) | (csd[2] >> 30);
    uint32_t c_size_mult = (csd[2] >> 15) & 0x07u;
    uint32_t shift = c_size_mult + 2u + read_bl_len;

    if (shift < 9u || shift >= 32u) {
        return 0u;
    }
    return (c_size + 1u) << (shift - 9u);
}

static uint32_t sdhci_sd_csd_sector_count(const uint32_t csd[4]) {
    uint32_t csd_struct = (csd[0] >> 30) & 0x3u;
    if (csd_struct == 1u) {
        /* SDHC/SDXC CSD Version 2.0: C_SIZE = CSD[69:48], capacity = (C_SIZE+1)*512KiB */
        uint32_t c_size = ((csd[1] & 0x3Fu) << 16) | ((csd[2] >> 16) & 0xFFFFu);
        uint32_t blocks_512k = c_size + 1u;
        if (blocks_512k > 0x3FFFFFu) {
            return 0xFFFFFFFFu;
        }
        return blocks_512k * 1024u;
    }
    return sdhci_csd_sector_count(csd);
}

static int sdhci_sd_app_cmd(sdhci_host_t *h, uint32_t rca_arg, uint8_t acmd,
                            uint32_t arg, uint8_t flags, uint32_t resp[4])
{
    uint32_t r55[4] = { 0 };
    int rc = sdhci_send_cmd_sync(h, SD_APP_CMD, rca_arg,
                                 SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                 0u, 0u, r55, 0u);
    if (rc != SDHCI_OK) {
        return rc;
    }
    return sdhci_send_cmd_sync(h, acmd, arg, flags, 0u, 0u, resp, 0u);
}

static int sdhci_init_sd_card(sdhci_host_t *h, uint32_t base_mhz) {
    uint32_t resp[4] = { 0 };
    uint32_t retries;
    int v2 = 0;
    int rc;

    /* SD CMD8: SEND_IF_COND (2.7-3.6V, check pattern 0xAA) */
    rc = sdhci_send_cmd_sync(h, SD_SEND_IF_COND, 0x000001AAu,
                             SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                             0u, 0u, resp, 0u);
    if (rc == SDHCI_OK && (resp[0] & 0xFFFu) == 0x1AAu) {
        v2 = 1;
    } else {
        (void)sdhci_reset(h, SDHCI_RESET_CMD);
        w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
    }

    /* ACMD41: SD_APP_OP_COND loop (3.2-3.4V window + HCS if v2) */
    resp[0] = 0u;
    for (retries = 0u; retries < 200u; retries++) {
        uint32_t arg = 0x00FF8000u | (v2 ? 0x40000000u : 0u);
        rc = sdhci_sd_app_cmd(h, 0u, SD_APP_OP_COND, arg, SDHCI_CMD_RESP_SHORT, resp);
        if (rc != SDHCI_OK) {
            return rc;
        }
        if (resp[0] & 0x80000000u) {
            break;
        }
        osal_mdelay(5u);
    }
    if ((resp[0] & 0x80000000u) == 0u) {
        osal_log("sdhci: SD ACMD41 busy timeout (ocr=0x%08x)\n", resp[0]);
        return SDHCI_ERR_TIMEOUT;
    }
    h->ocr = resp[0];
    h->high_capacity = (resp[0] & 0x40000000u) ? 1u : 0u;
    h->is_sd = 1u;

    /* CMD2: ALL_SEND_CID */
    rc = sdhci_send_cmd_sync(h, MMC_ALL_SEND_CID, 0u,
                             SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC, 0u, 0u, h->cid, 0u);
    if (rc != SDHCI_OK) {
        return rc;
    }

    /* CMD3: SEND_RELATIVE_ADDR (SD card publishes its own RCA in R6[31:16]) */
    rc = sdhci_send_cmd_sync(h, MMC_SET_RELATIVE_ADDR, 0u,
                             SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                             0u, 0u, resp, 0u);
    if (rc != SDHCI_OK) {
        return rc;
    }
    h->rca = (uint16_t)(resp[0] >> 16);
    if (h->rca == 0u) {
        return SDHCI_ERR_CARD;
    }

    /* CMD9: SEND_CSD */
    rc = sdhci_send_cmd_sync(h, MMC_SEND_CSD, (uint32_t)h->rca << 16,
                             SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC, 0u, 0u, h->csd, 0u);
    if (rc != SDHCI_OK) {
        return rc;
    }
    h->sector_count = sdhci_sd_csd_sector_count(h->csd);
    if (h->sector_count == 0u) {
        return SDHCI_ERR_CARD;
    }

    /* CMD7: SELECT_CARD */
    rc = sdhci_send_cmd_sync(h, MMC_SELECT_CARD, (uint32_t)h->rca << 16,
                             SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                             0u, 0u, resp, 500u);
    if (rc != SDHCI_OK) {
        return rc;
    }

    /* Raise clock to 25 MHz (Default Speed) */
    rc = sdhci_set_clock(h, 25000000u);
    if (rc != SDHCI_OK) {
        return rc;
    }

    /* ACMD6: switch to 4-bit bus width (arg = 2) */
    if (sdhci_sd_app_cmd(h, (uint32_t)h->rca << 16, SD_APP_SET_BUS_WIDTH, 2u,
                         SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                         resp) == SDHCI_OK) {
        sdhci_set_bus_width_reg(h, 4u);
    }

    /* CMD16: SET_BLOCKLEN = 512 (required for SDSC byte-addressed cards) */
    if (!h->high_capacity) {
        (void)sdhci_send_cmd_sync(h, MMC_SET_BLOCKLEN, SDHCI_SECTOR_SIZE,
                                  SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                  0u, 0u, resp, 0u);
    }

    h->card_ready = 1u;
    osal_log("sdhci: SD init ok: v%u base=%uMHz clk=%uHz %u-bit %s %s sectors=%u\n",
             h->spec_version + 1u, base_mhz, h->cur_clk_hz, h->bus_width,
             h->high_capacity ? "SDHC/XC" : "SDSC",
             h->use_adma2 ? "ADMA2" : "PIO",
             h->sector_count);
    return SDHCI_OK;
}

/* ---- ADMA2 Descriptor Table Builder ------------------------------------- */

static int sdhci_build_adma2_table(sdhci_host_t *h,
                                   const sdhci_sg_entry_t *sg,
                                   uint32_t sg_count,
                                   uint32_t expected_bytes)
{
    uint32_t i;
    uint32_t desc_idx = 0u;
    uint32_t total = 0u;

    if (!h->adma_desc || h->adma_max_descs == 0u || !sg || sg_count == 0u) {
        return SDHCI_ERR_PARAM;
    }

    for (i = 0u; i < sg_count; i++) {
        uint32_t addr = sg[i].phys_addr;
        uint32_t len = sg[i].len;

        if (len == 0u) {
            continue;
        }
        /* SDHCI ADMA2 requires 4-byte aligned buffer address and length */
        if ((addr & (SDHCI_ADMA2_ALIGN - 1u)) != 0u ||
            (len & (SDHCI_ADMA2_ALIGN - 1u)) != 0u) {
            return SDHCI_ERR_PARAM;
        }

        total += len;

        /* Split segments larger than 64 KiB into 32 KiB chunks (like Linux sdhci.c) */
        while (len > SDHCI_ADMA2_MAX_DESC_LEN) {
            uint32_t chunk = 32768u;
            if (desc_idx >= h->adma_max_descs) {
                return SDHCI_ERR_NOMEM;
            }
            h->adma_desc[desc_idx].attr = ADMA2_TRAN_VALID;
            h->adma_desc[desc_idx].len  = (uint16_t)chunk;
            h->adma_desc[desc_idx].addr = addr;
            desc_idx++;
            addr += chunk;
            len -= chunk;
        }

        if (len > 0u) {
            if (desc_idx >= h->adma_max_descs) {
                return SDHCI_ERR_NOMEM;
            }
            h->adma_desc[desc_idx].attr = ADMA2_TRAN_VALID;
            /* In 16-bit ADMA2 length mode, len==0 represents 65536 bytes */
            h->adma_desc[desc_idx].len  = (uint16_t)(len & 0xFFFFu);
            h->adma_desc[desc_idx].addr = addr;
            desc_idx++;
        }
    }

    if (desc_idx == 0u || total != expected_bytes) {
        return SDHCI_ERR_PARAM;
    }

    /*
     * Mark END on the last real TRAN descriptor rather than appending a NOP+END.
     * Required by Intel GLK/ADL-N (Linux SDHCI_QUIRK_NO_ENDATTR_IN_NOPDESC) and
     * standard across all SDHCI v2/v3/v4 implementations.
     */
    h->adma_desc[desc_idx - 1u].attr |= ADMA2_ATTR_END;
    osal_mb();

    return SDHCI_OK;
}

/* ---- Public Lifecycle API ----------------------------------------------- */

void sdhci_host_setup(sdhci_host_t *host, volatile void *mmio, uint32_t quirks) {
    memset(host, 0, sizeof(*host));
    host->mmio = mmio;
    host->quirks = quirks;
    host->rca = 1u;
    host->bus_width = 1u;
    host->cmd6_timeout_ms = 500u;
}

void sdhci_attach_adma(sdhci_host_t *host, sdhci_adma2_desc_t *va,
                       uint32_t phys_addr, uint32_t max_descs)
{
    host->adma_desc = va;
    host->adma_desc_phys = phys_addr;
    host->adma_max_descs = max_descs;
    host->adma_owned = 0u;
}

void sdhci_shutdown(sdhci_host_t *host) {
    if (!host) return;
    if (host->mmio) {
        w32(host, SDHCI_SIGNAL_ENABLE, 0u);
        w16(host, SDHCI_CLOCK_CONTROL, 0u);
    }
    if (host->adma_owned && host->adma_desc) {
        osal_dma_free(host->adma_desc,
                      (size_t)host->adma_max_descs * sizeof(sdhci_adma2_desc_t));
        host->adma_desc = NULL;
        host->adma_desc_phys = 0u;
        host->adma_max_descs = 0u;
        host->adma_owned = 0u;
    }
    host->card_ready = 0u;
    host->async_active = 0u;
}

#define SDHCI_MODE_TRY_HS       (1u << 0)
#define SDHCI_MODE_TRY_DDR52    (1u << 1)
#define SDHCI_MODE_TRY_HS200    (1u << 2)
#define SDHCI_MODE_TRY_HS400    (1u << 3)
#define SDHCI_MODE_TRY_HS400ES  (1u << 4)
#define SDHCI_MODE_TRY_ALL      (SDHCI_MODE_TRY_HS | SDHCI_MODE_TRY_DDR52 | \
                                 SDHCI_MODE_TRY_HS200 | SDHCI_MODE_TRY_HS400 | \
                                 SDHCI_MODE_TRY_HS400ES)

static const char *sdhci_timing_name(const sdhci_host_t *h) {
    switch (h->timing) {
    case SDHCI_TIMING_MMC_HS400:
        return h->enhanced_strobe ? "HS400ES" : "HS400";
    case SDHCI_TIMING_MMC_HS200:
        return "HS200";
    case SDHCI_TIMING_MMC_DDR52:
        return "DDR52";
    case SDHCI_TIMING_MMC_HS:
        return "HS";
    default:
        return "BC";
    }
}

static int sdhci_verify_ext_csd(sdhci_host_t *h) {
    uint8_t verify_csd[512];

    memset(verify_csd, 0, sizeof(verify_csd));
    if (sdhci_read_ext_csd(h, verify_csd) != SDHCI_OK) {
        return SDHCI_ERR_DATA;
    }
    if (verify_csd[EXT_CSD_REV] != h->ext_csd[EXT_CSD_REV] ||
        verify_csd[EXT_CSD_CARD_TYPE] != h->ext_csd[EXT_CSD_CARD_TYPE] ||
        memcmp(&verify_csd[EXT_CSD_SEC_CNT], &h->ext_csd[EXT_CSD_SEC_CNT], 4u) != 0) {
        return SDHCI_ERR_DATA;
    }
    return SDHCI_OK;
}

static int sdhci_try_switch_high_speed(sdhci_host_t *h) {
    uint8_t card_type = h->ext_csd[EXT_CSD_CARD_TYPE];
    uint32_t target_hz = 0u;

    if (!(h->caps & SDHCI_CAN_DO_HISPD)) {
        return SDHCI_OK;
    }
    if (card_type & EXT_CSD_CARD_TYPE_HS_52) {
        target_hz = 52000000u;
    } else if (card_type & EXT_CSD_CARD_TYPE_HS_26) {
        target_hz = 26000000u;
    } else {
        return SDHCI_OK;
    }

    if (sdhci_mmc_switch_no_stat(h, EXT_CSD_HS_TIMING, EXT_CSD_TIMING_HS,
                                 h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }

    sdhci_set_host_timing(h, SDHCI_TIMING_MMC_HS);
    if (sdhci_set_clock(h, target_hz) != SDHCI_OK ||
        sdhci_mmc_switch_status(h, h->cmd6_timeout_ms, 0) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    return sdhci_verify_ext_csd(h);
}

static void sdhci_try_switch_bus_width(sdhci_host_t *h) {
    /* Try 8-bit (if host supports it), then 4-bit, else stay at 1-bit.
     * Verify each candidate by re-reading EXT_CSD and comparing static fields
     * against the 1-bit EXT_CSD (matching Linux mmc_select_bus_width). */
    static const uint8_t widths[2] = { 8u, 4u };
    static const uint8_t ext_vals[2] = { EXT_CSD_BUS_WIDTH_8, EXT_CSD_BUS_WIDTH_4 };
    uint32_t start = ((h->caps & SDHCI_CAN_DO_8BIT) || (h->quirks & SDHCI_QUIRK_INTEL_EMMC)) ? 0u : 1u;
    uint32_t i;

    for (i = start; i < 2u; i++) {
        if (sdhci_mmc_switch(h, EXT_CSD_BUS_WIDTH, ext_vals[i], h->cmd6_timeout_ms) != SDHCI_OK) {
            continue;
        }
        sdhci_set_bus_width_reg(h, widths[i]);

        if (sdhci_verify_ext_csd(h) == SDHCI_OK) {
            return;
        }

        osal_log("sdhci: %u-bit bus width verification failed, falling back\n", widths[i]);
        sdhci_set_bus_width_reg(h, 1u);
        (void)sdhci_mmc_switch(h, EXT_CSD_BUS_WIDTH, EXT_CSD_BUS_WIDTH_1, h->cmd6_timeout_ms);
    }

    sdhci_set_bus_width_reg(h, 1u);
}

/* Ported from Linux mmc_select_hs400es() (drivers/mmc/core/mmc.c). */
static int sdhci_try_select_hs400es(sdhci_host_t *h) {
    uint32_t hs_hz = (h->ext_csd[EXT_CSD_CARD_TYPE] & EXT_CSD_CARD_TYPE_HS_52) ? 52000000u : 26000000u;

    /* 1. Switch to 8-bit SDR and verify */
    if (sdhci_mmc_switch(h, EXT_CSD_BUS_WIDTH, EXT_CSD_BUS_WIDTH_8, h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    sdhci_set_bus_width_reg(h, 8u);
    if (sdhci_verify_ext_csd(h) != SDHCI_OK) {
        return SDHCI_ERR_DATA;
    }

    /* 2. Step through High-Speed SDR @ <= 52 MHz */
    if (sdhci_mmc_switch_no_stat(h, EXT_CSD_HS_TIMING, EXT_CSD_TIMING_HS,
                                 h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    sdhci_set_host_timing(h, SDHCI_TIMING_MMC_HS);
    if (sdhci_set_clock(h, hs_hz) != SDHCI_OK ||
        sdhci_mmc_switch_status(h, h->cmd6_timeout_ms, 0) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }

    /* 3. Enable 8-bit DDR + Enhanced Strobe on card */
    if (sdhci_mmc_switch(h, EXT_CSD_BUS_WIDTH,
                         (uint8_t)(EXT_CSD_DDR_BUS_WIDTH_8 | EXT_CSD_BUS_WIDTH_STROBE),
                         h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }

    /* 4. Switch card to HS400 (Driver Type 0 / 50 ohm), enable host HS400 + 200 MHz + ES */
    if (sdhci_mmc_switch_no_stat(h, EXT_CSD_HS_TIMING, EXT_CSD_TIMING_HS400,
                                 h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    sdhci_set_host_timing(h, SDHCI_TIMING_MMC_HS400);
    if (sdhci_set_clock(h, 200000000u) != SDHCI_OK) {
        return SDHCI_ERR_TIMEOUT;
    }
    sdhci_intel_set_enhanced_strobe(h, 1);
    if (sdhci_mmc_switch_status(h, h->cmd6_timeout_ms, 0) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }

    /* 5. Verify 512-byte data read at 200 MHz DDR Enhanced Strobe */
    return sdhci_verify_ext_csd(h);
}

/* Ported from Linux mmc_select_hs200() + mmc_hs200_tuning() (drivers/mmc/core/mmc.c). */
static int sdhci_try_select_hs200(sdhci_host_t *h) {
    uint32_t hs_hz = (h->ext_csd[EXT_CSD_CARD_TYPE] & EXT_CSD_CARD_TYPE_HS_52) ? 52000000u : 26000000u;

    /* 1. Select widest working SDR bus (8-bit or 4-bit; 1-bit is invalid for HS200) */
    sdhci_try_switch_bus_width(h);
    if (h->bus_width < 4u) {
        return SDHCI_ERR_CARD;
    }

    /* 2. Switch card to HS200 (Driver Type 0), set host SDR104 timing at HS clock for CMD13 */
    if (sdhci_mmc_switch_no_stat(h, EXT_CSD_HS_TIMING, EXT_CSD_TIMING_HS200,
                                 h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    sdhci_set_host_timing(h, SDHCI_TIMING_MMC_HS200);
    if (sdhci_set_clock(h, hs_hz) != SDHCI_OK ||
        sdhci_mmc_switch_status(h, h->cmd6_timeout_ms, 1) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }

    /* 3. Raise clock to 200 MHz and execute CMD21 sampling clock tuning */
    if (sdhci_set_clock(h, 200000000u) != SDHCI_OK) {
        return SDHCI_ERR_TIMEOUT;
    }
    if (sdhci_execute_tuning(h, MMC_SEND_TUNING_BLOCK_HS200) != SDHCI_OK) {
        return SDHCI_ERR_DATA;
    }

    /* 4. Verify 512-byte data read at 200 MHz SDR */
    return sdhci_verify_ext_csd(h);
}

/* Ported from Linux mmc_select_hs400() (drivers/mmc/core/mmc.c).
 * Must be called immediately after sdhci_try_select_hs200() succeeds in 8-bit mode. */
static int sdhci_try_upgrade_hs200_to_hs400(sdhci_host_t *h) {
    uint32_t hs_hz = (h->ext_csd[EXT_CSD_CARD_TYPE] & EXT_CSD_CARD_TYPE_HS_52) ? 52000000u : 26000000u;

    if (h->bus_width != 8u) {
        return SDHCI_ERR_PARAM;
    }

    /* 1. Downgrade card timing from HS200 back to HS before dropping clock to <= 52 MHz
     *    (sdhci_set_host_timing preserves SDHCI_CTRL_TUNED_CLK in HOST_CONTROL2). */
    if (sdhci_mmc_switch_no_stat(h, EXT_CSD_HS_TIMING, EXT_CSD_TIMING_HS,
                                 h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    sdhci_set_host_timing(h, SDHCI_TIMING_MMC_HS);
    if (sdhci_set_clock(h, hs_hz) != SDHCI_OK ||
        sdhci_mmc_switch_status(h, h->cmd6_timeout_ms, 0) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }

    /* 2. Switch card bus width to 8-bit DDR */
    if (sdhci_mmc_switch(h, EXT_CSD_BUS_WIDTH, EXT_CSD_DDR_BUS_WIDTH_8,
                         h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }

    /* 3. Switch card timing to HS400 (Driver Type 0), set host HS400 + 200 MHz */
    if (sdhci_mmc_switch_no_stat(h, EXT_CSD_HS_TIMING, EXT_CSD_TIMING_HS400,
                                 h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    sdhci_set_host_timing(h, SDHCI_TIMING_MMC_HS400);
    if (sdhci_set_clock(h, 200000000u) != SDHCI_OK ||
        sdhci_mmc_switch_status(h, h->cmd6_timeout_ms, 0) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }

    /* 4. Verify 512-byte data read at 200 MHz DDR */
    return sdhci_verify_ext_csd(h);
}

/* Ported from Linux mmc_select_hs_ddr() (drivers/mmc/core/mmc.c).
 * Called after HS (<= 52 MHz) and 8-bit/4-bit SDR bus width are active. */
static int sdhci_try_upgrade_hs_to_ddr52(sdhci_host_t *h) {
    uint8_t ddr_ext = (h->bus_width == 8u) ? EXT_CSD_DDR_BUS_WIDTH_8 : EXT_CSD_DDR_BUS_WIDTH_4;

    if (h->timing != SDHCI_TIMING_MMC_HS || (h->bus_width != 8u && h->bus_width != 4u)) {
        return SDHCI_ERR_PARAM;
    }
    if (sdhci_mmc_switch_no_stat(h, EXT_CSD_BUS_WIDTH, ddr_ext,
                                 h->cmd6_timeout_ms) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    sdhci_set_host_timing(h, SDHCI_TIMING_MMC_DDR52);
    if (sdhci_mmc_switch_status(h, h->cmd6_timeout_ms, 0) != SDHCI_OK) {
        return SDHCI_ERR_CMD;
    }
    return sdhci_verify_ext_csd(h);
}

/* Ported from Linux __mmc_select_powerclass() / mmc_select_powerclass() (mmc.c):
 * Authorizes the eMMC 4.x/5.x controller to use its full 4/8-bit HS/DDR/HS200/HS400
 * current budget instead of staying throttled in default Power Class 0. */
static void sdhci_select_power_class(sdhci_host_t *h, uint8_t pwr) {
    uint8_t raw = 0u;
    uint8_t val;
    int is_ddr = (h->timing == SDHCI_TIMING_MMC_DDR52 ||
                  h->timing == SDHCI_TIMING_MMC_HS400) ? 1 : 0;

    if (h->bus_width != 4u && h->bus_width != 8u) {
        return;
    }

    if (pwr == SDHCI_POWER_180) {
        if (h->cur_clk_hz <= 26000000u) {
            raw = h->ext_csd[EXT_CSD_PWR_CL_26_195];
        } else if (h->cur_clk_hz <= 52000000u) {
            raw = is_ddr ? h->ext_csd[EXT_CSD_PWR_CL_DDR_52_195]
                         : h->ext_csd[EXT_CSD_PWR_CL_52_195];
        } else {
            raw = (is_ddr && h->ext_csd[EXT_CSD_PWR_CL_DDR_200_360] != 0u)
                  ? h->ext_csd[EXT_CSD_PWR_CL_DDR_200_360]
                  : h->ext_csd[EXT_CSD_PWR_CL_200_195];
        }
    } else {
        if (h->cur_clk_hz <= 26000000u) {
            raw = h->ext_csd[EXT_CSD_PWR_CL_26_360];
        } else if (h->cur_clk_hz <= 52000000u) {
            raw = is_ddr ? h->ext_csd[EXT_CSD_PWR_CL_DDR_52_360]
                         : h->ext_csd[EXT_CSD_PWR_CL_52_360];
        } else {
            raw = is_ddr ? h->ext_csd[EXT_CSD_PWR_CL_DDR_200_360]
                         : h->ext_csd[EXT_CSD_PWR_CL_200_360];
        }
    }

    val = (h->bus_width == 8u) ? (uint8_t)((raw >> 4) & 0x0Fu) : (uint8_t)(raw & 0x0Fu);
    if (val > 0u) {
        if (sdhci_mmc_switch(h, EXT_CSD_POWER_CLASS, val, h->cmd6_timeout_ms) == SDHCI_OK) {
            h->ext_csd[EXT_CSD_POWER_CLASS] = val;
        }
    }
}

static int sdhci_init_attempt(sdhci_host_t *h, uint32_t allow_modes, uint32_t *failed_mode_out) {
    uint32_t resp[4] = { 0 };
    uint32_t base_mhz;
    uint8_t pwr;
    int vdd_180 = 0;
    uint32_t retries;
    int rc;

    *failed_mode_out = 0u;

    h->card_ready = 0u;
    h->is_sd = 0u;
    h->async_active = 0u;
    h->async_used_acmd12 = 0u;
    h->async_wait_ready = 0u;
    h->async_need_recovery = 0u;
    h->high_speed = 0u;
    h->timing = SDHCI_TIMING_LEGACY;
    h->enhanced_strobe = 0u;
    h->use_auto_cmd23 = 0u;
    h->bus_width = 1u;
    h->sector_count = 0u;

    /* 1. Reset host controller completely */
    rc = sdhci_reset(h, SDHCI_RESET_ALL);
    if (rc != SDHCI_OK) {
        return rc;
    }

    /* Clear leftover UEFI HS200/HS400/tuning/UHS/v4 bits in Host Control 1 & 2 */
    w16(h, SDHCI_HOST_CONTROL2, 0u);
    w8(h, SDHCI_HOST_CONTROL, 0u);
    if (h->quirks & SDHCI_QUIRK_INTEL_EMMC) {
        uint32_t es = r32(h, SDHCI_INTEL_HS400_ES_REG);
        if (es & SDHCI_INTEL_HS400_ES_BIT) {
            w32(h, SDHCI_INTEL_HS400_ES_REG, es & ~SDHCI_INTEL_HS400_ES_BIT);
        }
    }

    /* 2. Read version and capabilities */
    h->spec_version = (uint8_t)(r16(h, SDHCI_HOST_VERSION) & SDHCI_SPEC_VER_MASK);
    h->caps  = r32(h, SDHCI_CAPABILITIES);
    h->caps1 = r32(h, SDHCI_CAPABILITIES_1);

    if (h->spec_version >= SDHCI_SPEC_300) {
        base_mhz = (h->caps >> 8) & 0xFFu;
    } else {
        base_mhz = (h->caps >> 8) & 0x3Fu;
    }
    if (base_mhz == 0u) {
        base_mhz = 200u; /* ADL-N / GLK default */
    }
    h->base_clk_hz = base_mhz * 1000000u;

    /* 3. Set up ADMA2 descriptor table if supported */
    h->use_adma2 = 0u;
    if (h->caps & SDHCI_CAN_DO_ADMA2) {
        if (!h->adma_desc) {
            uint64_t phys = 0u;
            size_t tbl_bytes = (size_t)SDHCI_ADMA2_MAX_DESCS * sizeof(sdhci_adma2_desc_t);
            void *va = osal_dma_alloc(tbl_bytes, 64u, &phys);
            if (va && phys != 0u && phys <= 0xFFFFFFFFu) {
                h->adma_desc = (sdhci_adma2_desc_t *)va;
                h->adma_desc_phys = (uint32_t)phys;
                h->adma_max_descs = SDHCI_ADMA2_MAX_DESCS;
                h->adma_owned = 1u;
            }
        }
        if (h->adma_desc && h->adma_desc_phys != 0u && h->adma_max_descs > 0u) {
            h->use_adma2 = 1u;
        }
    }

    /* 4. Select supported bus voltage from CAPABILITIES
     *    SD cards require 3.3V initial VDD; eMMC prefers 1.8V when available. */
    pwr = SDHCI_POWER_180;
    if (h->quirks & SDHCI_QUIRK_SD_CARD) {
        if ((r32(h, SDHCI_PRESENT_STATE) & SDHCI_CARD_PRESENT) == 0u) {
            return SDHCI_ERR_CARD;
        }
        if (h->caps & SDHCI_CAN_VDD_330) {
            pwr = SDHCI_POWER_330;
        } else if (h->caps & SDHCI_CAN_VDD_300) {
            pwr = SDHCI_POWER_300;
        }
    } else if (!(h->caps & SDHCI_CAN_VDD_180)) {
        if (h->caps & SDHCI_CAN_VDD_330) {
            pwr = SDHCI_POWER_330;
        } else if (h->caps & SDHCI_CAN_VDD_300) {
            pwr = SDHCI_POWER_300;
        }
    }
    sdhci_set_power(h, pwr);

    /* Enable 1.8V signaling in HOST_CONTROL2 whenever 1.8V VDD is selected */
    if (!(h->quirks & SDHCI_QUIRK_SD_CARD) &&
        pwr == SDHCI_POWER_180 &&
        h->spec_version >= SDHCI_SPEC_300) {
        w16(h, SDHCI_HOST_CONTROL2, SDHCI_CTRL_VDD_180);
        osal_mdelay(5u);
        vdd_180 = 1;
    }

    /* 5. Timeout control, status enables (polling during init) */
    w8(h, SDHCI_TIMEOUT_CONTROL, 0x0Eu);
    w32(h, SDHCI_INT_ENABLE, SDHCI_INT_ENABLE_MASK);
    w32(h, SDHCI_SIGNAL_ENABLE, 0u);
    w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);

    /* 6. Identification clock <= 400 kHz + >= 74 clock cycles */
    rc = sdhci_set_clock(h, 400000u);
    if (rc != SDHCI_OK) {
        return rc;
    }
    osal_mdelay(2u);

    /* 7. CMD0: GO_IDLE_STATE */
    rc = sdhci_send_cmd_sync(h, MMC_GO_IDLE_STATE, 0u, SDHCI_CMD_RESP_NONE, 0u, 0u, NULL, 0u);
    if (rc != SDHCI_OK) {
        osal_log("sdhci: CMD0 failed (%d)\n", rc);
        return rc;
    }
    osal_mdelay(2u);

    /* If explicitly configured for SD card slot, run SD initialization directly */
    if (h->quirks & SDHCI_QUIRK_SD_CARD) {
        return sdhci_init_sd_card(h, base_mhz);
    }

    /* 8. CMD1: SEND_OP_COND loop (sector mode bit 30 + full eMMC voltage window 0x40FF8080) */
    resp[0] = 0u;
    for (retries = 0u; retries < 200u; retries++) {
        rc = sdhci_send_cmd_sync(h, MMC_SEND_OP_COND, 0x40FF8080u,
                                 SDHCI_CMD_RESP_SHORT, 0u, 0u, resp, 0u);
        if (rc != SDHCI_OK) {
            if (retries == 0u) {
                /* Card rejected MMC CMD1: try SD/SDHC/SDXC init fallback */
                (void)sdhci_reset(h, SDHCI_RESET_CMD);
                w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);
                (void)sdhci_send_cmd_sync(h, MMC_GO_IDLE_STATE, 0u, SDHCI_CMD_RESP_NONE, 0u, 0u, NULL, 0u);
                osal_mdelay(2u);
                return sdhci_init_sd_card(h, base_mhz);
            }
            osal_log("sdhci: CMD1 failed (%d)\n", rc);
            return rc;
        }
        if (resp[0] & 0x80000000u) {
            break;
        }
        osal_mdelay(5u);
    }
    if ((resp[0] & 0x80000000u) == 0u) {
        osal_log("sdhci: CMD1 OCR busy timeout (ocr=0x%08x)\n", resp[0]);
        return SDHCI_ERR_TIMEOUT;
    }
    h->ocr = resp[0];
    h->high_capacity = (resp[0] & 0x40000000u) ? 1u : 0u;

    /* 9. CMD2: ALL_SEND_CID */
    rc = sdhci_send_cmd_sync(h, MMC_ALL_SEND_CID, 0u,
                             SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC, 0u, 0u, h->cid, 0u);
    if (rc != SDHCI_OK) {
        osal_log("sdhci: CMD2 failed (%d)\n", rc);
        return rc;
    }

    /* 10. CMD3: SET_RELATIVE_ADDR (RCA = 1) */
    h->rca = 1u;
    rc = sdhci_send_cmd_sync(h, MMC_SET_RELATIVE_ADDR, (uint32_t)h->rca << 16,
                             SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                             0u, 0u, resp, 0u);
    if (rc != SDHCI_OK) {
        osal_log("sdhci: CMD3 failed (%d)\n", rc);
        return rc;
    }

    /* 11. CMD9: SEND_CSD */
    rc = sdhci_send_cmd_sync(h, MMC_SEND_CSD, (uint32_t)h->rca << 16,
                             SDHCI_CMD_RESP_LONG | SDHCI_CMD_CRC, 0u, 0u, h->csd, 0u);
    if (rc != SDHCI_OK) {
        osal_log("sdhci: CMD9 failed (%d)\n", rc);
        return rc;
    }

    /* 12. CMD7: SELECT_CARD */
    rc = sdhci_send_cmd_sync(h, MMC_SELECT_CARD, (uint32_t)h->rca << 16,
                             SDHCI_CMD_RESP_SHORT_BUSY | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                             0u, 0u, resp, 500u);
    if (rc != SDHCI_OK) {
        osal_log("sdhci: CMD7 failed (%d)\n", rc);
        return rc;
    }

    /* 13. Raise clock to 25 MHz (backward-compatible MMC speed) */
    rc = sdhci_set_clock(h, 25000000u);
    if (rc != SDHCI_OK) {
        return rc;
    }

    /* 14. CMD8: SEND_EXT_CSD (512 bytes) */
    memset(h->ext_csd, 0, sizeof(h->ext_csd));
    rc = sdhci_read_ext_csd(h, h->ext_csd);
    if (rc == SDHCI_OK) {
        h->sector_count = ((uint32_t)h->ext_csd[EXT_CSD_SEC_CNT + 0u]) |
                          ((uint32_t)h->ext_csd[EXT_CSD_SEC_CNT + 1u] << 8) |
                          ((uint32_t)h->ext_csd[EXT_CSD_SEC_CNT + 2u] << 16) |
                          ((uint32_t)h->ext_csd[EXT_CSD_SEC_CNT + 3u] << 24);
        if (h->ext_csd[EXT_CSD_GENERIC_CMD6_TIME] != 0u) {
            h->cmd6_timeout_ms = (uint32_t)h->ext_csd[EXT_CSD_GENERIC_CMD6_TIME] * 10u;
            if (h->cmd6_timeout_ms < 500u) {
                h->cmd6_timeout_ms = 500u;
            }
        }
    }

    if (h->sector_count == 0u) {
        h->sector_count = sdhci_csd_sector_count(h->csd);
    }

    /*
     * Boot-device safety: a sector-addressed (>2 GB) device whose EXT_CSD could
     * not be read has no trustworthy capacity (the CSD only describes 2 GB), and
     * a zero capacity makes every bounds check meaningless. Refuse to come ready
     * rather than risk writing outside the real partition layout.
     */
    if (h->sector_count == 0u || (rc != SDHCI_OK && h->high_capacity)) {
        h->sector_count = 0u;
        h->card_ready = 0u;
        osal_log("sdhci: init failed: capacity unknown (EXT_CSD rc=%d)\n", rc);
        return SDHCI_ERR_CARD;
    }

    /* 15. Negotiate highest supported JEDEC bus timing (HS400ES -> HS400 -> HS200 ->
     *     DDR52 -> HS52 -> BC25), verified by a live 512-byte EXT_CSD read, and
     *     enable eMMC 4.5+ volatile write cache when present. */
    if (rc == SDHCI_OK) {
        uint8_t card_type = h->ext_csd[EXT_CSD_CARD_TYPE];
        int host_8bit    = ((h->caps & SDHCI_CAN_DO_8BIT) || (h->quirks & SDHCI_QUIRK_INTEL_EMMC)) ? 1 : 0;
        int host_sdr104  = (vdd_180 && (h->caps1 & SDHCI_SUPPORT_SDR104)) ? 1 : 0;
        int host_ddr50   = (vdd_180 && (h->caps1 & SDHCI_SUPPORT_DDR50)) ? 1 : 0;
        int host_hs400   = (vdd_180 && host_8bit && (h->caps1 & SDHCI_SUPPORT_HS400)) ? 1 : 0;
        int host_hs400es = (host_hs400 && (h->quirks & SDHCI_QUIRK_INTEL_HS400_ES)) ? 1 : 0;
        uint32_t cache_kb = ((uint32_t)h->ext_csd[EXT_CSD_CACHE_SIZE + 0u]) |
                            ((uint32_t)h->ext_csd[EXT_CSD_CACHE_SIZE + 1u] << 8) |
                            ((uint32_t)h->ext_csd[EXT_CSD_CACHE_SIZE + 2u] << 16) |
                            ((uint32_t)h->ext_csd[EXT_CSD_CACHE_SIZE + 3u] << 24);

        if ((allow_modes & SDHCI_MODE_TRY_HS400ES) &&
            host_hs400es &&
            (card_type & EXT_CSD_CARD_TYPE_HS400_1_8V) &&
            h->ext_csd[EXT_CSD_STROBE_SUPPORT] != 0u) {
            if (sdhci_try_select_hs400es(h) != SDHCI_OK) {
                osal_log("sdhci: HS400ES negotiation failed, retrying lower speed\n");
                *failed_mode_out = SDHCI_MODE_TRY_HS400ES;
                return SDHCI_ERR_DATA;
            }
        } else if ((allow_modes & SDHCI_MODE_TRY_HS200) &&
                   host_sdr104 &&
                   (card_type & EXT_CSD_CARD_TYPE_HS200_1_8V)) {
            if (sdhci_try_select_hs200(h) != SDHCI_OK) {
                osal_log("sdhci: HS200 negotiation failed, retrying lower speed\n");
                *failed_mode_out = SDHCI_MODE_TRY_HS200 | SDHCI_MODE_TRY_HS400;
                return SDHCI_ERR_DATA;
            }
            if ((allow_modes & SDHCI_MODE_TRY_HS400) &&
                host_hs400 &&
                (card_type & EXT_CSD_CARD_TYPE_HS400_1_8V) &&
                h->bus_width == 8u) {
                if (sdhci_try_upgrade_hs200_to_hs400(h) != SDHCI_OK) {
                    osal_log("sdhci: HS400 upgrade failed, falling back to HS200\n");
                    *failed_mode_out = SDHCI_MODE_TRY_HS400;
                    return SDHCI_ERR_DATA;
                }
            }
        } else {
            if ((allow_modes & SDHCI_MODE_TRY_HS) &&
                (h->caps & SDHCI_CAN_DO_HISPD) &&
                (card_type & (EXT_CSD_CARD_TYPE_HS_52 | EXT_CSD_CARD_TYPE_HS_26))) {
                if (sdhci_try_switch_high_speed(h) != SDHCI_OK) {
                    osal_log("sdhci: HS SDR switch failed, falling back to 25 MHz BC\n");
                    *failed_mode_out = SDHCI_MODE_TRY_HS | SDHCI_MODE_TRY_DDR52;
                    return SDHCI_ERR_DATA;
                }
            }
            sdhci_try_switch_bus_width(h);

            if ((allow_modes & SDHCI_MODE_TRY_DDR52) &&
                host_ddr50 &&
                (card_type & EXT_CSD_CARD_TYPE_DDR_1_8V) &&
                h->timing == SDHCI_TIMING_MMC_HS &&
                (h->bus_width == 8u || h->bus_width == 4u)) {
                if (sdhci_try_upgrade_hs_to_ddr52(h) != SDHCI_OK) {
                    osal_log("sdhci: DDR52 upgrade failed, falling back to HS SDR\n");
                    *failed_mode_out = SDHCI_MODE_TRY_DDR52;
                    return SDHCI_ERR_DATA;
                }
            }
        }

        sdhci_select_power_class(h, pwr);

        if (h->ext_csd[EXT_CSD_REV] >= 6u && cache_kb > 0u) {
            if (sdhci_mmc_switch(h, EXT_CSD_CACHE_CTRL, 1u, h->cmd6_timeout_ms) == SDHCI_OK) {
                h->ext_csd[EXT_CSD_CACHE_CTRL] = 1u;
            }
        }
    }

    /* Enable SDHCI v3.00+ hardware Auto-CMD23 for MMC spec >= 3.x (all eMMC 4.x/5.x).
     * Eliminates open-ended Auto-CMD12 pipeline aborts on multi-block reads/writes. */
    if (!h->is_sd &&
        h->spec_version >= SDHCI_SPEC_300 &&
        ((((h->csd[0] >> 26) & 0x0Fu) >= 3u) || h->ext_csd[EXT_CSD_REV] > 0u)) {
        h->use_auto_cmd23 = 1u;
    }

    /* 16. CMD16: SET_BLOCKLEN = 512 (required for byte-addressed cards) */
    if (!h->high_capacity) {
        (void)sdhci_send_cmd_sync(h, MMC_SET_BLOCKLEN, SDHCI_SECTOR_SIZE,
                                  SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC | SDHCI_CMD_INDEX,
                                  0u, 0u, resp, 0u);
    }

    h->card_ready = 1u;
    osal_log("sdhci: init ok: v%u base=%uMHz clk=%uHz %u-bit %s %s sectors=%u\n",
             h->spec_version + 1u, base_mhz, h->cur_clk_hz, h->bus_width,
             sdhci_timing_name(h),
             h->use_adma2 ? "ADMA2" : "PIO",
             h->sector_count);
    return SDHCI_OK;
}

int sdhci_init(sdhci_host_t *h) {
    uint32_t allow_modes = SDHCI_MODE_TRY_ALL;
    uint32_t pass;

    if (!h || !h->mmio) {
        return SDHCI_ERR_PARAM;
    }

    for (pass = 0u; pass < 6u; pass++) {
        uint32_t failed_mode = 0u;
        int rc = sdhci_init_attempt(h, allow_modes, &failed_mode);
        if (rc == SDHCI_OK || failed_mode == 0u || (allow_modes & failed_mode) == 0u) {
            return rc;
        }
        allow_modes &= ~failed_mode;
    }
    return sdhci_init_attempt(h, 0u, &pass);
}

/* ---- Block Transfer Helpers --------------------------------------------- */

static void sdhci_prepare_rw_cmd(sdhci_host_t *h, int is_write, uint32_t lba,
                                 uint16_t blocks, int use_dma,
                                 uint8_t *cmd_out, uint32_t *arg_out,
                                 uint16_t *xfer_mode_out)
{
    uint16_t mode = use_dma ? SDHCI_TRNS_DMA : 0u;
    if (!is_write) {
        mode |= SDHCI_TRNS_READ;
    }

    if (blocks == 1u) {
        *cmd_out = is_write ? MMC_WRITE_BLOCK : MMC_READ_SINGLE_BLOCK;
    } else {
        *cmd_out = is_write ? MMC_WRITE_MULTIPLE_BLOCK : MMC_READ_MULTIPLE_BLOCK;
        mode |= SDHCI_TRNS_MULTI | SDHCI_TRNS_BLK_CNT_EN;
        if (h->use_auto_cmd23) {
            mode |= SDHCI_TRNS_AUTO_CMD23;
        } else {
            mode |= SDHCI_TRNS_AUTO_CMD12;
        }
    }

    *arg_out = h->high_capacity ? lba : (lba * SDHCI_SECTOR_SIZE);
    *xfer_mode_out = mode;
}

/* ---- Synchronous ADMA2 Transfer ----------------------------------------- */

static int sdhci_rw_adma_sg_once(sdhci_host_t *h, int is_write, uint32_t lba,
                                 uint16_t blocks, const sdhci_sg_entry_t *sg,
                                 uint32_t sg_count)
{
    uint8_t cmd_idx;
    uint32_t arg;
    uint16_t xfer_mode;
    uint32_t resp[4] = { 0 };
    uint32_t st;
    uint32_t loops;
    int rc;

    rc = sdhci_build_adma2_table(h, sg, sg_count, (uint32_t)blocks * SDHCI_SECTOR_SIZE);
    if (rc != SDHCI_OK) {
        return rc;
    }

    rc = sdhci_wait_inhibit(h, SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT, 500u);
    if (rc != SDHCI_OK) {
        return rc;
    }

    sdhci_select_dma_mode(h, 1);
    w32(h, SDHCI_ADMA_ADDRESS, h->adma_desc_phys);
    if (h->spec_version >= SDHCI_SPEC_300) {
        w32(h, SDHCI_ADMA_ADDRESS_HI, 0u);
    }

    w32(h, SDHCI_SIGNAL_ENABLE, 0u);
    w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);

    sdhci_prepare_rw_cmd(h, is_write, lba, blocks, 1, &cmd_idx, &arg, &xfer_mode);

    if (xfer_mode & SDHCI_TRNS_AUTO_CMD23) {
        w32(h, SDHCI_ARGUMENT2, (uint32_t)blocks);
    }
    w16(h, SDHCI_BLOCK_SIZE, SDHCI_MAKE_BLKSZ(7u, SDHCI_SECTOR_SIZE));
    w16(h, SDHCI_BLOCK_COUNT, blocks);
    w16(h, SDHCI_TRANSFER_MODE, xfer_mode);
    w32(h, SDHCI_ARGUMENT, arg);
    w16(h, SDHCI_COMMAND,
        SDHCI_MAKE_CMD(cmd_idx, SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC |
                                SDHCI_CMD_INDEX | SDHCI_CMD_DATA));

    /* Wait for TRANSFER_COMPLETE (or error) */
    loops = 1000000u; /* 5 s */
    for (;;) {
        st = r32(h, SDHCI_INT_STATUS);
        if (st & SDHCI_INT_ERROR) {
            h->last_int_status = st;
            h->last_adma_err = r8(h, SDHCI_ADMA_ERROR);
            h->last_acmd_err = r16(h, SDHCI_AUTO_CMD_STATUS);
            if ((st & SDHCI_INT_AUTO_CMD_ERR) && (xfer_mode & SDHCI_TRNS_AUTO_CMD23)) {
                h->use_auto_cmd23 = 0u;
            }
            w32(h, SDHCI_INT_STATUS, st);
            return (st & SDHCI_INT_ADMA_ERROR) ? SDHCI_ERR_ADMA : SDHCI_ERR_DATA;
        }
        if (st & SDHCI_INT_DATA_END) {
            w32(h, SDHCI_INT_STATUS, st);
            break;
        }
        if (loops-- == 0u) {
            return SDHCI_ERR_TIMEOUT;
        }
        osal_udelay(5u);
    }

    resp[0] = r32(h, SDHCI_RESPONSE);
    h->last_r1_status = resp[0];
    if (resp[0] & MMC_R1_STATUS_ERR_MASK) {
        return SDHCI_ERR_CARD;
    }
    if ((xfer_mode & SDHCI_TRNS_AUTO_CMD12) != 0u) {
        uint32_t acmd12_r1 = r32(h, SDHCI_RESPONSE + 0x0Cu);
        if (acmd12_r1 & MMC_R1_STATUS_ERR_MASK) {
            h->last_r1_status = acmd12_r1;
            return SDHCI_ERR_CARD;
        }
    }

    if (is_write) {
        rc = sdhci_wait_card_ready(h, 1000u);
        if (rc != SDHCI_OK) {
            return rc;
        }
    }

    return SDHCI_OK;
}

int sdhci_rw_adma_sg(sdhci_host_t *h, int is_write, uint32_t lba,
                     uint16_t blocks, const sdhci_sg_entry_t *sg,
                     uint32_t sg_count)
{
    uint32_t attempt;
    int rc = SDHCI_ERR_PARAM;

    if (!h || !h->card_ready || !h->use_adma2 || h->async_active) {
        return SDHCI_ERR_BUSY;
    }
    if (h->async_need_recovery) {
        h->async_need_recovery = 0u;
        sdhci_recover_error(h);
    }
    if (blocks == 0u) {
        return SDHCI_OK;
    }
    if (h->sector_count == 0u || lba >= h->sector_count || blocks > h->sector_count - lba) {
        return SDHCI_ERR_PARAM;
    }

    for (attempt = 0u; attempt < SDHCI_IO_RETRIES; attempt++) {
        rc = sdhci_rw_adma_sg_once(h, is_write, lba, blocks, sg, sg_count);
        if (rc == SDHCI_OK) {
            return SDHCI_OK;
        }
        if (rc == SDHCI_ERR_PARAM || rc == SDHCI_ERR_NOMEM) {
            return rc;
        }
        sdhci_recover_error(h);
    }
    return rc;
}

int sdhci_rw_adma(sdhci_host_t *h, int is_write, uint32_t lba,
                  uint16_t blocks, void *buf)
{
    sdhci_sg_entry_t sg[SDHCI_ADMA2_MAX_DESCS];
    uint32_t sg_count = 0u;
    uint32_t rem = (uint32_t)blocks * SDHCI_SECTOR_SIZE;
    const uint8_t *cur = (const uint8_t *)buf;

    if (!buf && blocks > 0u) {
        return SDHCI_ERR_PARAM;
    }
    if (blocks == 0u) {
        return SDHCI_OK;
    }

    /* Split across 4 KB pages and coalesce physically contiguous pages */
    while (rem > 0u) {
        uint32_t page_off = (uint32_t)((uintptr_t)cur & 0xFFFu);
        uint32_t chunk = 4096u - page_off;
        uint64_t phys;
        if (chunk > rem) {
            chunk = rem;
        }
        phys = osal_virt_to_phys(cur);
        if (phys == 0u || phys > 0xFFFFFFFFu || (phys & 3u) != 0u) {
            return SDHCI_ERR_PARAM;
        }
        if (sg_count > 0u &&
            sg[sg_count - 1u].phys_addr + sg[sg_count - 1u].len == (uint32_t)phys &&
            sg[sg_count - 1u].len + chunk <= SDHCI_ADMA2_MAX_DESC_LEN) {
            sg[sg_count - 1u].len += chunk;
        } else {
            if (sg_count >= SDHCI_ADMA2_MAX_DESCS) {
                return SDHCI_ERR_NOMEM;
            }
            sg[sg_count].phys_addr = (uint32_t)phys;
            sg[sg_count].len = chunk;
            sg_count++;
        }
        cur += chunk;
        rem -= chunk;
    }

    return sdhci_rw_adma_sg(h, is_write, lba, blocks, sg, sg_count);
}

/* ---- Synchronous PIO Transfer (Fallback) -------------------------------- */

int sdhci_rw_pio(sdhci_host_t *h, int is_write, uint32_t lba,
                 uint16_t blocks, void *buf)
{
    uint32_t attempt;
    int rc = SDHCI_ERR_PARAM;

    if (!h || !h->card_ready || h->async_active) {
        return SDHCI_ERR_BUSY;
    }
    if (h->async_need_recovery) {
        h->async_need_recovery = 0u;
        sdhci_recover_error(h);
    }
    if (blocks == 0u) {
        return SDHCI_OK;
    }
    if (!buf) {
        return SDHCI_ERR_PARAM;
    }
    if (h->sector_count == 0u || lba >= h->sector_count || blocks > h->sector_count - lba) {
        return SDHCI_ERR_PARAM;
    }

    for (attempt = 0u; attempt < SDHCI_IO_RETRIES; attempt++) {
        uint8_t cmd_idx;
        uint32_t arg;
        uint16_t xfer_mode;
        uint32_t resp[4] = { 0 };

        w32(h, SDHCI_SIGNAL_ENABLE, 0u);
        sdhci_select_dma_mode(h, 0);
        sdhci_prepare_rw_cmd(h, is_write, lba, blocks, 0, &cmd_idx, &arg, &xfer_mode);

        rc = sdhci_send_cmd_sync(h, cmd_idx, arg,
                                 SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC |
                                 SDHCI_CMD_INDEX | SDHCI_CMD_DATA,
                                 xfer_mode, blocks, resp, 0u);
        if (rc == SDHCI_OK) {
            h->last_r1_status = resp[0];
            if (resp[0] & MMC_R1_STATUS_ERR_MASK) {
                rc = SDHCI_ERR_CARD;
            } else {
                rc = sdhci_pio_data_phase(h, is_write, (uint8_t *)buf, blocks);
                if (rc == SDHCI_OK && (xfer_mode & SDHCI_TRNS_AUTO_CMD12) != 0u) {
                    uint32_t acmd12_r1 = r32(h, SDHCI_RESPONSE + 0x0Cu);
                    if (acmd12_r1 & MMC_R1_STATUS_ERR_MASK) {
                        h->last_r1_status = acmd12_r1;
                        rc = SDHCI_ERR_CARD;
                    }
                }
            }
        } else if ((h->last_int_status & SDHCI_INT_AUTO_CMD_ERR) &&
                   (xfer_mode & SDHCI_TRNS_AUTO_CMD23)) {
            h->use_auto_cmd23 = 0u;
        }

        if (rc == SDHCI_OK && is_write) {
            rc = sdhci_wait_card_ready(h, 1000u);
        }

        if (rc == SDHCI_OK) {
            return SDHCI_OK;
        }
        sdhci_recover_error(h);
    }

    return rc;
}

/* ---- Asynchronous ADMA2 API (Win98 HwStartIo / HwInterrupt) ------------- */

int sdhci_start_adma_sg(sdhci_host_t *h, int is_write, uint32_t lba,
                        uint16_t blocks, const sdhci_sg_entry_t *sg,
                        uint32_t sg_count)
{
    uint8_t cmd_idx;
    uint32_t arg;
    uint16_t xfer_mode;
    int rc;

    if (!h || !h->card_ready || !h->use_adma2) {
        return SDHCI_ERR_PARAM;
    }
    if (h->async_active) {
        return SDHCI_ERR_BUSY;
    }
    if (h->async_need_recovery) {
        h->async_need_recovery = 0u;
        sdhci_recover_error(h);
    }
    if (blocks == 0u) {
        return SDHCI_ERR_PARAM;
    }
    if (h->sector_count == 0u || lba >= h->sector_count || blocks > h->sector_count - lba) {
        return SDHCI_ERR_PARAM;
    }

    rc = sdhci_build_adma2_table(h, sg, sg_count, (uint32_t)blocks * SDHCI_SECTOR_SIZE);
    if (rc != SDHCI_OK) {
        return rc;
    }

    rc = sdhci_wait_inhibit(h, SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT, 200u);
    if (rc != SDHCI_OK) {
        sdhci_recover_error(h);
        return rc;
    }

    sdhci_select_dma_mode(h, 1);
    w32(h, SDHCI_ADMA_ADDRESS, h->adma_desc_phys);
    if (h->spec_version >= SDHCI_SPEC_300) {
        w32(h, SDHCI_ADMA_ADDRESS_HI, 0u);
    }

    w32(h, SDHCI_INT_STATUS, 0xFFFFFFFFu);

    sdhci_prepare_rw_cmd(h, is_write, lba, blocks, 1, &cmd_idx, &arg, &xfer_mode);

    if (xfer_mode & SDHCI_TRNS_AUTO_CMD23) {
        w32(h, SDHCI_ARGUMENT2, (uint32_t)blocks);
    }
    w16(h, SDHCI_BLOCK_SIZE, SDHCI_MAKE_BLKSZ(7u, SDHCI_SECTOR_SIZE));
    w16(h, SDHCI_BLOCK_COUNT, blocks);
    w16(h, SDHCI_TRANSFER_MODE, xfer_mode);
    w32(h, SDHCI_ARGUMENT, arg);

    h->async_active = 1u;
    h->async_is_write = is_write ? 1u : 0u;
    h->async_used_acmd12 = (xfer_mode & SDHCI_TRNS_AUTO_CMD12) ? 1u : 0u;
    h->async_blocks = blocks;
    h->async_lba = lba;

    /*
     * Arm IRQ for TRANSFER_COMPLETE and all CMD/DATA/ACMD12/ADMA errors.
     * Deliberately leave SDHCI_INT_RESPONSE and SDHCI_INT_DMA_END unmasked
     * in INT_ENABLE only (not SIGNAL_ENABLE) so each I/O raises a single IRQ.
     */
    w32(h, SDHCI_SIGNAL_ENABLE, SDHCI_INT_DATA_END | SDHCI_INT_ERR_ENABLE_MASK);
    osal_mb();

    w16(h, SDHCI_COMMAND,
        SDHCI_MAKE_CMD(cmd_idx, SDHCI_CMD_RESP_SHORT | SDHCI_CMD_CRC |
                                SDHCI_CMD_INDEX | SDHCI_CMD_DATA));
    return SDHCI_OK;
}

int sdhci_handle_irq(sdhci_host_t *h, int *completed_out, int *xfer_status_out) {
    uint32_t st;
    uint32_t active_mask;

    if (completed_out) *completed_out = 0;
    if (xfer_status_out) *xfer_status_out = SDHCI_OK;

    if (!h || !h->mmio) {
        return 0;
    }

    st = r32(h, SDHCI_INT_STATUS);
    active_mask = r32(h, SDHCI_SIGNAL_ENABLE);

    /* If nothing signaled (or bus reads all-1s after removal/power-off), this IRQ isn't ours */
    if (st == 0xFFFFFFFFu || active_mask == 0xFFFFFFFFu ||
        active_mask == 0u || (st & (active_mask | SDHCI_INT_ERROR)) == 0u) {
        return 0;
    }

    /* Acknowledge all latched status bits */
    w32(h, SDHCI_INT_STATUS, st);

    if (!h->async_active) {
        w32(h, SDHCI_SIGNAL_ENABLE, 0u);
        return 1;
    }

    if ((st & SDHCI_INT_ERROR) || (st & SDHCI_INT_ERR_ENABLE_MASK)) {
        int err = (st & SDHCI_INT_ADMA_ERROR) ? SDHCI_ERR_ADMA :
                  ((st & (SDHCI_INT_TIMEOUT | SDHCI_INT_CRC |
                          SDHCI_INT_END_BIT | SDHCI_INT_INDEX)) ? SDHCI_ERR_CMD : SDHCI_ERR_DATA);
        h->last_int_status = st;
        h->last_adma_err = r8(h, SDHCI_ADMA_ERROR);
        h->last_acmd_err = r16(h, SDHCI_AUTO_CMD_STATUS);
        if ((st & SDHCI_INT_AUTO_CMD_ERR) && !h->async_used_acmd12) {
            h->use_auto_cmd23 = 0u;
        }
        w32(h, SDHCI_SIGNAL_ENABLE, 0u);
        h->async_active = 0u;
        h->async_need_recovery = 1u;
        if (completed_out) *completed_out = 1;
        if (xfer_status_out) *xfer_status_out = err;
        return 1;
    }

    if (st & SDHCI_INT_DATA_END) {
        uint32_t r1 = r32(h, SDHCI_RESPONSE);
        uint32_t acmd12_r1 = h->async_used_acmd12 ? r32(h, SDHCI_RESPONSE + 0x0Cu) : 0u;
        int status = SDHCI_OK;

        w32(h, SDHCI_SIGNAL_ENABLE, 0u);
        h->async_active = 0u;
        h->last_r1_status = (acmd12_r1 & MMC_R1_STATUS_ERR_MASK) ? acmd12_r1 : r1;

        if ((r1 | acmd12_r1) & MMC_R1_STATUS_ERR_MASK) {
            status = SDHCI_ERR_CARD;
            h->async_need_recovery = 1u;
        } else if (h->async_is_write) {
            if (h->quirks & SDHCI_QUIRK_ASYNC_DEFER_READY) {
                int ready = sdhci_poll_card_ready_once(h);
                if (ready == 0) {
                    h->async_wait_ready = 1u;
                    return 1;
                }
                if (ready < 0) {
                    status = ready;
                    h->async_need_recovery = 1u;
                }
            } else {
                status = sdhci_wait_card_ready(h, 500u);
                if (status != SDHCI_OK) {
                    h->async_need_recovery = 1u;
                }
            }
        }

        if (completed_out) *completed_out = 1;
        if (xfer_status_out) *xfer_status_out = status;
        return 1;
    }

    return 1;
}

void sdhci_abort_async(sdhci_host_t *h) {
    if (!h || !h->mmio) return;
    w32(h, SDHCI_SIGNAL_ENABLE, 0u);
    h->async_active = 0u;
    h->async_wait_ready = 0u;
    h->async_need_recovery = 0u;
    sdhci_recover_error(h);
}

int sdhci_flush_cache(sdhci_host_t *h) {
    if (!h || !h->card_ready) {
        return SDHCI_ERR_PARAM;
    }
    if (h->is_sd) {
        return SDHCI_OK;
    }
    /* EXT_CSD_CACHE_SIZE [249..252] > 0 and EXT_CSD_CACHE_CTRL [33] != 0 */
    if (h->ext_csd[EXT_CSD_CACHE_CTRL] != 0u) {
        w32(h, SDHCI_SIGNAL_ENABLE, 0u);
        return sdhci_mmc_switch(h, EXT_CSD_FLUSH_CACHE, 1u, 2000u);
    }
    return SDHCI_OK;
}
