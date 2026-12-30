/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S31 radio: bring-up without the Wi-Fi stack, tuning, analog filter, RX gain
 * (docs/HARDWARE-ACCESS-ESP32S31.md §6).
 */
#include "s31.h"

#include "chip_regs.h"
#include "esp_phy_cert_test.h"
#include "esp_phy_init.h"
#include "esp_private/esp_modem_clock.h"
#include "esp_private/phy.h"
#include "esp_rom_sys.h"
#include "nvs_flash.h"
#include "phy_private.h"

#define PLL_STEP_US 50u          /* §6.4: until the comparator is right */

/* librftest.a references this application symbol; ESPIQ has no RF-test console. */
int cmd_parse(char *cmd, char *name, int *argc, char **argv);
int cmd_parse(char *cmd, char *name, int *argc, char **argv)
{
    (void)cmd; (void)name; (void)argc; (void)argv;
    return -1;
}

static uint32_t analog_read(uint32_t block, uint32_t reg) { return phy_i2c_readReg(block, S31_ANALOG_HOST, reg); }

static void analog_set(uint32_t block, uint32_t reg, uint32_t mask, uint32_t v)
{
    phy_i2c_writeReg(block, S31_ANALOG_HOST, reg, (analog_read(block, reg) & ~mask) | v);
}

static void prepare_rx(void)
{
    phy_pbus_workmode();
    phy_pbus_xpd_tx_off();
    phy_pbus_xpd_rx_on(1);
    phy_set_rxclk_en(1);
    phy_set_txclk_en(0);
}

/* ---------- tuning (§6.3, §6.4) ---------- */

static uint32_t pll_status(void) { return analog_read(S31_PLL_BLOCK, S31_PLL_STATUS_REG) >> 2 & 3u; }

static uint32_t pll_try(int cap)
{
    phy_i2c_writeReg(S31_PLL_BLOCK, S31_ANALOG_HOST, S31_PLL_CAP_REG, (uint32_t)cap & 0xffu);
    analog_set(S31_PLL_BLOCK, S31_PLL_CAP_HIGH_REG, S31_PLL_CAP_HIGH, cap >> 8 ? S31_PLL_CAP_HIGH : 0);
    esp_rom_delay_us(PLL_STEP_US);
    return pll_status();
}

/* Below 2340 MHz the PHY does not go far enough with the capacitor. Takes the centre of the range that locks. */
static bool pll_by_hand(void)
{
    analog_set(S31_PLL_BLOCK, S31_PLL_MANUAL_REG, S31_PLL_MANUAL, S31_PLL_MANUAL);
    for (int low = 0, high = S31_PLL_CAP_MAX; low <= high;) {
        const int cap = (low + high) / 2;
        const uint32_t status = pll_try(cap);
        if (status == S31_PLL_MORE) low = cap + 1;
        else if (status == S31_PLL_LESS) high = cap - 1;
        else if (status != S31_PLL_LOCKED) return false;
        else {
            int first = cap, last = cap;
            while (first > 0 && pll_try(first - 1) == S31_PLL_LOCKED) first--;
            while (last < S31_PLL_CAP_MAX && pll_try(last + 1) == S31_PLL_LOCKED) last++;
            return pll_try((first + last) / 2) == S31_PLL_LOCKED;
        }
    }
    return false;
}

static bool move_pll(uint32_t khz)
{
    const uint32_t mhz = (khz + 500u) / 1000u;
    phy_set_freq(mhz, (int32_t)khz - (int32_t)(mhz * 1000u));
    return pll_status() == S31_PLL_LOCKED || pll_by_hand();
}

espiq_err_t s31_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)sid;
    const uint64_t billion = 1000000000u, scale = (uint64_t)((int64_t)billion + corr_ppb);
    const uint32_t khz = (uint32_t)((hz * scale / billion + 500u) / 1000u);
    *actual_hz = (khz * 1000ull * billion + scale / 2) / scale;
    if (!move_pll(khz)) return ESPIQ_ERR_HW;
    reg_set(S31_PACKET_WDT0_REG, S31_PACKET_WDT_MASK, 0);
    reg_set(S31_PACKET_WDT1_REG, S31_PACKET_WDT_MASK, 0);
    return ESPIQ_OK;
}

/* ---------- filter and gain (§6.5) ---------- */

void s31_filter_for(uint32_t native_hz)
{
    const uint32_t code = native_hz == 80000000u ? S31_FILTER_54MHZ : native_hz == 40000000u ? S31_FILTER_30MHZ
                                                                                            : S31_FILTER_13MHZ;
    for (uint32_t k = 0; k < 2; k++) {
        analog_set(S31_FILTER_BLOCK, S31_FILTER_RX_REG_I + k, S31_FILTER_MASK, code);
        analog_set(S31_FILTER_BLOCK, S31_FILTER_TX_REG_I + k, S31_FILTER_MASK, code);
    }
}

/* Gain index, reported as relative cdB = index x 100. By register: during a stream no function of the ROM is safe
 * (§3.7). */
espiq_err_t s31_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb)
{
    (void)sid;
    const int index = (cdb + 50) / 100;
    if (index < 0 || index > S31_GAIN_INDEX_MAX) return ESPIQ_ERR_RANGE;
    reg_set(S31_GAIN_REG, S31_GAIN_MASK, (uint32_t)index << S31_GAIN_INDEX_S | (automatic ? 0 : S31_GAIN_FORCE));
    *actual_cdb = index * 100;
    return ESPIQ_OK;
}

/* ---------- bring-up (§6.5) ---------- */

espiq_err_t s31_init(void)
{
    esp_err_t e = nvs_flash_init();   /* the PHY keeps its calibration data in NVS */
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) return ESPIQ_ERR_HW;
    esp_wifi_power_domain_on();
    modem_clock_module_enable(PERIPH_WIFI_MODULE);
    esp_phy_enable(PHY_MODEM_WIFI);
    phy_track_pll_deinit();           /* its timer uses ROM data that lies in the RF-SRAM (§3.7) */
    reg_write(S31_MAC_GAIN_REG, reg_read(S31_MAC_GAIN_REG) | S31_MAC_GAIN_EN);
    phy_chip_set_chan(2412, 0);
    prepare_rx();
    s31_dump_init();
    return ESPIQ_OK;
}
