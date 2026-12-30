/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * ESP32-S31 radio: bring-up without the Wi-Fi stack (docs/HARDWARE-ACCESS-ESP32S31.md §6.5).
 */
#include "s31.h"

#include "chip_regs.h"
#include "esp_phy_cert_test.h"
#include "esp_phy_init.h"
#include "esp_private/esp_modem_clock.h"
#include "esp_private/phy.h"
#include "nvs_flash.h"
#include "phy_private.h"

/* librftest.a references this application symbol; ESPIQ has no RF-test console. */
int cmd_parse(char *cmd, char *name, int *argc, char **argv);
int cmd_parse(char *cmd, char *name, int *argc, char **argv)
{
    (void)cmd; (void)name; (void)argc; (void)argv;
    return -1;
}

static void prepare_rx(void)
{
    phy_pbus_workmode();
    phy_pbus_xpd_tx_off();
    phy_pbus_xpd_rx_on(1);
    phy_set_rxclk_en(1);
    phy_set_txclk_en(0);
}

static bool pll_locked(void)
{
    return !(phy_i2c_readReg(S31_PLL_BLOCK, S31_ANALOG_HOST, S31_PLL_STATUS_REG) & S31_PLL_STATUS_MASK);
}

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
    phy_set_freq(2440, 0);
    prepare_rx();
    return pll_locked() ? ESPIQ_OK : ESPIQ_ERR_HW;
}
