/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Private PHY, RF-test and ROM symbols of the ESP32-C6, for ESP-IDF v6.1 (PLAN.md 2.3). Declarations only; behaviour
 * and sources in docs/HARDWARE-ACCESS-ESP32C6.md §2.4, §6, §7. Nothing outside the chip includes this.
 */
#ifndef ESPIQ_C6_PHY_PRIVATE_H
#define ESPIQ_C6_PHY_PRIVATE_H

#include <stdint.h>

/* §2.4 bring-up [HW] */
void esp_wifi_bt_power_domain_on(void);
void phy_wifi_enable_set(uint8_t on);

/* §6.2 tuning [HW] */
int chip_v7_set_chan(uint32_t mhz, uint32_t bandwidth);
void phy_set_freq(uint32_t mhz, int32_t offset_khz);

/* §2.4 step 4: receive path on [HW] */
void ram_stop_tx_tone(int v);
void pbus_workmode(void);
void rom_pbus_force_test(uint32_t block, uint32_t mode, uint32_t value);    /* registers only [RE] */
void rom_pbus_xpd_tx_off(void);
void ram_pbus_xpd_rx_on(int v);
void set_rxclk_en(int v);

/* §10.1 calibration results of the transmitter [HW] */
extern const uint8_t phy_param[];
#define C6_PHY_TX_IQ 0xd0u            /* uint16_t: [6:0] and [12:7] of the correction */

/* §7.1 gain [HW] */
void force_rx_gain(int force, int index, int zero);

/* §6.4 analog registers [HW] */
uint8_t rom_chip_i2c_readReg(uint32_t block, uint32_t host, uint32_t reg);
void rom_chip_i2c_writeReg(uint32_t block, uint32_t host, uint32_t reg, uint32_t value);

#endif
