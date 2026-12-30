/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Private PHY symbols of the ESP32 binary libraries and ROM, for ESP-IDF v6.1 (PLAN.md 2.3). Declarations only;
 * behaviour and sources in docs/HARDWARE-ACCESS-ESP32.md §6, §10. Nothing outside the chip includes this.
 */
#ifndef ESPIQ_E32_PHY_PRIVATE_H
#define ESPIQ_E32_PHY_PRIVATE_H

/* §6 tuning [HW]: channel centre in MHz; or mhz + offset / 1024, xtal 0 */
void set_chanfreq(unsigned mhz, unsigned mode);
void rom_set_rf_freq_offset(unsigned xtal, unsigned mhz, int offset);
void rom_pbus_workmode(void);
void rom_pbus_xpd_tx_off(void);
void rom_pbus_xpd_rx_on(int v);
void rom_set_rxclk_en(int v);

/* §10.1 [HW] */
void rom_stop_tx_tone(int v);
void ram_pbus_force_test(unsigned block, unsigned mode, unsigned value);

/* analog registers through the internal I2C bus [HW] */
unsigned ram_chip_i2c_readReg(unsigned block, unsigned host, unsigned reg);
void ram_chip_i2c_writeReg(unsigned block, unsigned host, unsigned reg, unsigned value);

#endif
