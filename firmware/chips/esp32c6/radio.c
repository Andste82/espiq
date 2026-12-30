/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-C6 radio: bring-up without the Wi-Fi stack, tuning, analog filter, RX gain.
 * Sequences and facts: docs/HARDWARE-ACCESS-ESP32C6.md §2.4 (bring-up), §6 (tuning), §7 (gain, filter).
 */
#include "c6.h"

#include "chip_regs.h"
#include "esp_phy_init.h"
#include "esp_private/esp_modem_clock.h"
#include "hal/modem_lpcon_ll.h"
#include "hal/modem_syscon_ll.h"
#include "nvs_flash.h"
#include "phy_private.h"

#define DIVIDER_BELOW_KHZ 2210000u   /* §6.3 */

/* librftest.a references this application symbol (§2.4); ESPIQ has no RF-test console. */
int cmd_parse(char *cmd, char *name, int *argc, char **argv);
int cmd_parse(char *cmd, char *name, int *argc, char **argv)
{
    (void)cmd; (void)name; (void)argc; (void)argv;
    return -1;
}

static int gain_index = C6_GAIN_AGC_INDEX;
static bool gain_forced, filter_narrow;
static uint8_t filter_wide[2];       /* what the channel setup has written */

static void analog_set(uint32_t block, uint32_t reg, uint32_t mask, uint32_t v)
{
    const uint32_t old = rom_chip_i2c_readReg(block, C6_ANALOG_HOST, reg);
    rom_chip_i2c_writeReg(block, C6_ANALOG_HOST, reg, (old & ~mask) | v);
}

static void apply_filter(void)
{
    for (uint32_t k = 0; k < 2; k++)
        analog_set(C6_FILTER_BLOCK, C6_FILTER_REG_I + k, C6_FILTER_MASK,
                   filter_narrow ? C6_FILTER_NARROW : filter_wide[k]);
}

void c6_filter(bool narrow)
{
    filter_narrow = narrow;
    apply_filter();
}

void c6_modem_clocks(void)
{
    reg_write(C6_MODEM_CLK_CONF_REG, 0xffffffffu);
    reg_write(C6_MODEM_CLK_CONF1_REG, 0x0007ffffu);
    reg_write(C6_MODEM_CLK_FORCE_REG, 0xffffffffu);
}

static void apply_gain(void) { force_rx_gain(gain_forced, gain_index, 0); }

void c6_pll_divider(bool on) { analog_set(C6_PLL_BLOCK, C6_PLL_DIVIDER_REG, C6_PLL_DIVIDER, on ? C6_PLL_DIVIDER : 0); }

static void move_pll(uint32_t khz)
{
    const uint32_t mhz = (khz + 500u) / 1000u;
    phy_set_freq(mhz, (int32_t)khz - (int32_t)(mhz * 1000u));
}

void c6_set_pll(const c6_lo_t *lo)
{
    move_pll(lo->pll_khz);
    c6_pll_divider(lo->divided);
}

/* §6.2, §2.4 step 4 and 5 */
static void set_receiver(const c6_lo_t *lo)
{
    c6_pll_divider(false);
    chip_v7_set_chan(C6_SETUP_CHANNEL_MHZ, 0);
    move_pll(lo->pll_khz);
    ram_stop_tx_tone(1);
    pbus_workmode();
    rom_pbus_xpd_tx_off();
    ram_pbus_xpd_rx_on(1);
    set_rxclk_en(1);
    c6_pll_divider(lo->divided);
    for (uint32_t k = 0; k < 2; k++)
        filter_wide[k] = rom_chip_i2c_readReg(C6_FILTER_BLOCK, C6_ANALOG_HOST, C6_FILTER_REG_I + k) & C6_FILTER_MASK;
    apply_filter();
    apply_gain();                    /* the calls above give the gain back to the AGC (§7.1) */
}

espiq_err_t c6_init(void)
{
    /* The modem keeps its state over a chip reset (§2.4 step 1). */
    modem_syscon_ll_reset_all(&MODEM_SYSCON);
    modem_lpcon_ll_reset_all(&MODEM_LPCON);
    esp_err_t e = nvs_flash_init();   /* the PHY keeps its calibration data in NVS */
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) return ESPIQ_ERR_HW;
    esp_wifi_bt_power_domain_on();
    modem_clock_module_mac_reset(PERIPH_WIFI_MODULE);
    modem_clock_module_enable(PERIPH_WIFI_MODULE);
    esp_phy_enable(PHY_MODEM_WIFI);
    phy_wifi_enable_set(1);
    set_receiver(&(c6_lo_t){.pll_khz = 2450000u});
    return c6_tx_init();
}

void c6_lo(uint64_t hz, int32_t corr_ppb, c6_lo_t *lo, uint64_t *actual_hz)
{
    const uint64_t billion = 1000000000u, scale = (uint64_t)((int64_t)billion + corr_ppb);
    const uint64_t wanted = hz * scale / billion;
    lo->divided = wanted < DIVIDER_BELOW_KHZ * 1000ull;
    lo->pll_khz = (uint32_t)(((lo->divided ? wanted * 6u / 5u : wanted) + 500u) / 1000u);
    const uint64_t lo_hz = lo->divided ? lo->pll_khz * 5000ull / 6u : lo->pll_khz * 1000ull;
    *actual_hz = (lo_hz * billion + scale / 2) / scale;
}

/* Only the receiver tunes here: the transmitter gets its frequency when it goes on. */
espiq_err_t c6_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz)
{
    (void)sid;
    c6_lo_t lo;
    c6_lo(hz, corr_ppb, &lo, actual_hz);
    set_receiver(&lo);
    return ESPIQ_OK;
}

/* §7.1: gain index, reported as relative cdB = index x 100 */
espiq_err_t c6_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb)
{
    (void)sid;
    const int index = (cdb + 50) / 100;
    if (index < 0 || index > C6_GAIN_INDEX_MAX) return ESPIQ_ERR_RANGE;
    gain_forced = !automatic;
    gain_index = automatic ? C6_GAIN_AGC_INDEX : index;
    apply_gain();
    *actual_cdb = index * 100;
    return ESPIQ_OK;
}
