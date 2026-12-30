/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C5 radio: bring-up without the Wi-Fi stack, tuning with the kHz PLL offset, RX gain.
 * Sequences and facts: docs/HARDWARE-ACCESS-ESP32C5.md §2.5 (bring-up), §6.1-6.2 (tuning), §7.1 (gain).
 */
#include "c5.h"

#include "chip_regs.h"
#include "esp_phy_cert_test.h"
#include "esp_private/esp_modem_clock.h"
#include "nvs_flash.h"
#include "phy_private.h"

/* librftest.a references this application symbol (C5 §2.5); ESPIQ has no RF-test console. */
int cmd_parse(char *cmd, char *name, int *argc, char **argv);
int cmd_parse(char *cmd, char *name, int *argc, char **argv)
{
    (void)cmd; (void)name; (void)argc; (void)argv;
    return -1;
}

/* §6.1: channel plus RX path; ≈ 0.7-1.1 ms. wide: the PHY's 40 MHz mode (§7.2). */
static void prepare_rx(uint32_t mhz, bool wide)
{
    phy_set_chanfreq(mhz, wide);
    phy_stop_tx_tone(1);
    phy_pbus_workmode();
    phy_pbus_xpd_tx_off();
    phy_pbus_xpd_rx_on(1);
    phy_set_rxclk_en(1);
}

espiq_err_t c5_init(void)
{
    esp_err_t e = nvs_flash_init();   /* the PHY keeps its calibration data in NVS */
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) return ESPIQ_ERR_HW;
    esp_wifi_power_domain_on();
    esp_phy_rftest_config(1);
    esp_phy_rftest_init();
    esp_phy_test_start_stop(0);
    /* Without the BT modem clock every access to the dump engine waits for a bus timeout (§2.5 step 6). */
    modem_clock_module_enable(PERIPH_BT_MODULE);
    prepare_rx(2440, false);
    /* ESPIQ does not use the Wi-Fi MAC, and from esp_phy_rftest_init() on, while its clock runs, single DMA accesses
     * fail: reads return zero, writes are lost (§2.5 step 8). */
    reg_write(C5_MODEM_CLK_CONF1_REG, reg_read(C5_MODEM_CLK_CONF1_REG) & ~C5_MODEM_CLK_WIFIMAC);
    c5_rx_init();
    return c5_tx_init();
}

/* §6.2: the LO is a whole MHz plus an int16 kHz offset in the PHY's state, honoured by every retune. The nearest
 * MHz is used, so the offset stays within ±500 kHz, where the calibration (done on whole MHz) is known to hold. */
uint32_t c5_set_lo(uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    const uint64_t billion = 1000000000u, scale = (uint64_t)((int64_t)billion + corr_ppb);
    const uint32_t khz = (uint32_t)((hz * scale / billion + 500u) / 1000u);
    const uint32_t mhz = (khz + 500u) / 1000u;
    *(volatile int16_t *)(phy_param + C5_PHY_PARAM_PLL_OFFSET_KHZ) = (int16_t)((int32_t)khz - (int32_t)(mhz * 1000u));
    *actual_hz = (khz * 1000ull * billion + scale / 2) / scale;
    return mhz;
}

static uint32_t rx_mhz = 2440;
static uint8_t normal_i, normal_q;     /* filter codes the PHY has calibrated */
static int gain_index = C5_GAIN_AGC_INDEX;
static bool gain_forced;

static void apply_gain(void) { phy_force_rx_gain(gain_forced, gain_index); }

espiq_err_t c5_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)sid;
    const uint32_t mhz = c5_set_lo(hz, corr_ppb, actual_hz);
    const bool streaming = c5_ring_pause();
    rx_mhz = mhz;
    prepare_rx(mhz, false);
    apply_gain();     /* tuning gives the gain back to the AGC (§7.1) */
    if (streaming) c5_ring_resume();
    return ESPIQ_OK;
}

/* §7.2 */
static uint8_t filter_code(uint32_t reg, uint8_t code)
{
    const uint8_t old = phy_chip_i2c_readReg(C5_FILTER_BLOCK, C5_ANALOG_HOST, reg);
    phy_chip_i2c_writeReg(C5_FILTER_BLOCK, C5_ANALOG_HOST, reg, (old & ~C5_FILTER_MASK) | (code & C5_FILTER_MASK));
    return old;
}

void c5_filter_wide(uint8_t code)
{
    prepare_rx(rx_mhz, true);
    normal_i = filter_code(C5_FILTER_REG_I, code);
    normal_q = filter_code(C5_FILTER_REG_Q, code);
    apply_gain();
}

void c5_filter_normal(void)
{
    prepare_rx(rx_mhz, false);
    filter_code(C5_FILTER_REG_I, normal_i);
    filter_code(C5_FILTER_REG_Q, normal_q);
    apply_gain();
}

/* §7.1: gain index ≈ 1 dB per step; reported as relative cdB = index × 100. */
espiq_err_t c5_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb)
{
    (void)sid;
    int idx = (cdb + 50) / 100;
    if (idx < 0 || idx > C5_GAIN_INDEX_MAX) return ESPIQ_ERR_RANGE;
    gain_forced = !automatic;
    gain_index = automatic ? C5_GAIN_AGC_INDEX : idx;
    apply_gain();
    *actual_cdb = idx * 100;
    return ESPIQ_OK;
}
