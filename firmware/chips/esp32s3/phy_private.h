/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Private PHY, RF-test and ROM symbols of the ESP32-S3, for ESP-IDF v6.1 (PLAN.md 2.3). Declarations only; behaviour
 * and sources in docs/HARDWARE-ACCESS-ESP32S3.md. Nothing outside the chip includes this.
 */
#ifndef ESPIQ_S3_PHY_PRIVATE_H
#define ESPIQ_S3_PHY_PRIVATE_H

#include <stdint.h>

/* §2.2 bring-up and the receive path [HW] */
void phy_wifi_enable_set(uint8_t on);
void stop_tx_tone(int v);
void force_txon_mode(int on, int b, int c);        /* §10.1 */
void rom_pbus_debugmode(void);
void rom_pbus_workmode(void);
void rom_pbus_xpd_tx_off(void);
void rom_pbus_xpd_rx_on(int on);
void rom_set_rxclk_en(int on);
void rom_set_txclk_en(int on);

/* §6.2 tuning [HW] */
void set_chanfreq(uint32_t mhz, uint32_t bandwidth);
void set_rf_freq_offset(uint32_t crystal, uint32_t mhz, int32_t khz);

/* §6.4 analog registers [HW] */
uint8_t rom_chip_i2c_readReg(uint32_t block, uint32_t host, uint32_t reg);
void rom_chip_i2c_writeReg(uint32_t block, uint32_t host, uint32_t reg, uint32_t value);

/* §7.1, §10.1, §10.4 [HW] */
void force_rx_gain(int force, int index, int zero);
void rom_pbus_xpd_tx_on(int pa, int bb);
void force_tx_gain(int gain, int bb, int zero);

#endif
