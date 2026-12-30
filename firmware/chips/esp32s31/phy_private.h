/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Private PHY symbols of the ESP32-S31 binary libraries and its ROM, for ESP-IDF v6.1 (PLAN.md 2.3). Declarations
 * only; behaviour and sources in docs/HARDWARE-ACCESS-ESP32S31.md §6. Nothing outside the chip includes this.
 */
#ifndef ESPIQ_S31_PHY_PRIVATE_H
#define ESPIQ_S31_PHY_PRIVATE_H

#include <stdint.h>

/* §6.3 tuning [HW] */
void phy_chip_set_chan(uint32_t mhz, uint32_t cbw);
void phy_set_freq(uint32_t mhz, int32_t offset_khz);

/* §6.1, §6.5 RX preparation [HW] */
void phy_pbus_workmode(void);
void phy_pbus_xpd_tx_off(void);
void phy_pbus_xpd_rx_on(int on);
void phy_set_rxclk_en(int on);
void phy_set_txclk_en(int on);

/* §5.1 transmitter [HW] */
extern uint8_t phy_param[];
void phy_pbus_debugmode(void);
void phy_pbus_force_test(uint32_t block, uint32_t mode, uint32_t value);   /* registers only, no data of the ROM */
void phy_pbus_xpd_tx_on(uint32_t pa, uint32_t bb);
uint32_t phy_txbbgain_to_index(uint32_t bb);
void phy_pbus_set_dco(const uint16_t *dco);
void phy_dac_rate_set(uint32_t rate);

/* §6.2 analog registers [HW] */
uint8_t phy_i2c_readReg(uint32_t block, uint32_t host, uint32_t reg);
void phy_i2c_writeReg(uint32_t block, uint32_t host, uint32_t reg, uint32_t value);

#endif
