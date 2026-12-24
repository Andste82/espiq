/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * Internal interface between the files of the ESP32 chip layer. */
#ifndef ESPIQ_E32_H
#define ESPIQ_E32_H

#include "espiq/hal.h"

/* For functions of the loops on core 1: a block of RAM from which core 0 fetches nothing (core1.ld). */
#ifdef ESP_PLATFORM
#define E32_CORE1 __attribute__((section(".core1.text")))
#else
#define E32_CORE1
#endif

/* radio.c */
espiq_err_t e32_init(void);
espiq_err_t e32_tune(uint8_t sid, uint64_t hz, int32_t corr_ppb, uint64_t *actual_hz);
espiq_err_t e32_set_gain(uint8_t sid, int32_t cdb, bool automatic, int32_t *actual_cdb);
espiq_err_t e32_set_corrections(uint8_t sid, uint8_t dc_mode, uint8_t iq_mode);
/* The transmit chain takes the radio: the next tuning has to switch the receive path on again. */
void e32_receiver_lost(void);
/* For core 1 during a stream: DC_CORR of the receiver, and a number that changes with every set gain. */
extern volatile uint8_t e32_dc_mode, e32_gain_changes;
/* What the PLL has to be set to for hz: mhz + offset / 1024 MHz, and the frequency that gives. false: too much. */
typedef struct { uint32_t mhz; int32_t offset; uint64_t actual_hz; } e32_lo_t;
bool e32_lo(uint64_t hz, int32_t corr_ppb, e32_lo_t *lo);
bool e32_is_channel(const e32_lo_t *lo);  /* the centre of a Wi-Fi channel: faster to reach */
void e32_set_lo(const e32_lo_t *lo);      /* the PLL to any other frequency, after a channel was set */
/* Analog filter, §7.2: 0 widest ... 127 narrowest. Waits until it has settled if that changes something. */
#define E32_FILTER_STREAM 127u
void e32_set_filter(uint8_t code);

/* capture.c. The bank mode register also holds bits of the IDF: core 1 must not read it during a stream (erratum
 * CPU-3.10), so it writes e32_owner_base() | mode << E32_OWNER_SHIFT, with the base taken before. */
void e32_bank_mode(uint32_t mode);
uint32_t e32_owner_base(void);
espiq_err_t e32_snapshot(const espiq_profile_t *p, uint32_t n, const uint32_t **words);

/* core1.c. Loops that own core 1 with its interrupts masked. The loop returns soon after e32_core1_stop is set. */
void e32_core1_init(void);
void e32_core1_run(void (*loop)(void));   /* clears the flag, starts the loop and returns; core 1 must be free */
bool e32_core1_busy(void);
/* Sets the flag and waits; a loop that does not end in time restarts the chip. */
void e32_core1_join(uint32_t limit_us);
extern volatile bool e32_core1_stop;

/* uart_driver.c: the uart_dev_t with the host, for a last message. */
extern volatile void *e32_line;

/* reset.c. The only safe restart: it also ends a transmission (§10.6). For any context of any core. */
void e32_reset(void) __attribute__((noreturn));

extern const espiq_rx_engine_t e32_rx_engine;
extern const espiq_tx_engine_t e32_tx_engine;

/* tx.c: the RTC watchdog. guard: runs from now on; alive: the control loop feeds it, except while transmitting. */
void e32_guard(void);
void e32_alive(void);
const espiq_caps_t *e32_caps(uint8_t transport, uint32_t baud);

#endif
