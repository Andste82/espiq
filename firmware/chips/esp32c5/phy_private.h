/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * Private PHY and RF-test symbols of the ESP32-C5 binary libraries, for ESP-IDF v6.1 (PLAN.md 2.3). Declarations
 * only; behaviour and sources in docs/HARDWARE-ACCESS-ESP32C5.md §2.5, §6, §7. Nothing outside the chip includes this.
 */
#ifndef ESPIQ_C5_PHY_PRIVATE_H
#define ESPIQ_C5_PHY_PRIVATE_H

#include <stdbool.h>
#include <stdint.h>

/* §6.1 channel setting and RX preparation [HW] */
void phy_set_chanfreq(uint32_t mhz, uint32_t mode);
void phy_stop_tx_tone(uint32_t v);
void phy_pbus_workmode(void);
void phy_pbus_force_test(uint32_t block, uint32_t mode, uint32_t value);    /* registers only [RE] */
void phy_pbus_xpd_tx_off(void);
void phy_pbus_xpd_rx_on(uint32_t v);
void phy_set_rxclk_en(uint32_t v);

/* §7.2 analog registers [HW] */
uint8_t phy_chip_i2c_readReg(uint32_t block, uint32_t host, uint32_t reg);
void phy_chip_i2c_writeReg(uint32_t block, uint32_t host, uint32_t reg, uint32_t value);

/* §7.1 gain [HW] */
void phy_force_rx_gain(int force, int index);

/* §2.5 bring-up through the RF-test API (CONFIG_ESP_PHY_ENABLE_CERT_TEST) [HW] */
void esp_phy_test_start_stop(uint8_t v);

/* §3.3 dump engine snapshot from librftest.a [HW]/[RE]: count - 1, 0, 0, rate code * 2, then zeros. Blocks. */
void adctrig(uint32_t n, uint32_t mode, uint32_t b, uint32_t rate, uint32_t a4, uint32_t gmode, uint32_t gain_a,
             uint32_t gain_b, uint32_t a8);

/* §6.2 PHY private state; int16 at +30 = RF PLL offset in kHz [RE] */
extern uint8_t phy_param[];

/* §10.5 calibration results of the transmitter in phy_param, two int8_t each: amplitude and phase [HW] */
#define C5_PHY_TX_IQ_2G 164u
#define C5_PHY_TX_IQ_5G 194u
#define C5_PHY_TX_IQ_CHANNELS 7u

#endif
