/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * What the loops of core 1 touch of the hardware: the dump engine, the owner of the banks, playback, the cycle counter.
 * The host tests put a simulated engine in its place. */
#ifndef ESPIQ_S3_ENGINE_HW_H
#define ESPIQ_S3_ENGINE_HW_H

#include <stdbool.h>
#include <stdint.h>

#include "chip_regs.h"

#define S3_RX_WORD_CYCLES 15u          /* 240 MHz / 16 MSa/s */
#define S3_TX_WORD_CYCLES 6u           /* 240 MHz / 40 MSa/s. All clocks come from one crystal: exact */

#ifdef ESP_PLATFORM
#include "espiq/platform.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define S3_LOOP IRAM_ATTR __attribute__((noinline))

static inline uint32_t *s3_hw_bank(uint32_t b) { return (uint32_t *)S3_BANKS_START + b * S3_BANK_WORDS; }
static inline uint32_t s3_hw_cycles(void) { return espiq_cycles(); }
/* Words written so far, modulo the ring. */
static inline uint32_t s3_hw_index(void) { return reg_read(S3_DUMP_INDEX_REG) & (S3_BANK_WORDS - 1u); }
/* owners: S3_OWNER_0, S3_OWNER_1. The read makes sure that the bank is handed over before anything else happens. */
static inline __attribute__((always_inline)) void s3_hw_owner(uint32_t owners)
{
    __asm__ volatile("memw" ::: "memory");
    reg_write(S3_OWNER_REG, (reg_read(S3_OWNER_REG) & ~S3_OWNER_MASK) | owners);
    __asm__ volatile("memw" ::: "memory");
    (void)reg_read(S3_OWNER_REG);
}
/* 16 MSa/s into a ring of one bank's length, which begins at 0. */
static inline void s3_hw_capture(void)
{
    const uint32_t ctrl = S3_DUMP_16M | S3_DUMP_RING | S3_BANK_WORDS;
    reg_write(S3_PLAY_REG, 0);
    reg_write(S3_DUMP_CTRL_REG, ctrl);
    reg_write(S3_DUMP_CTRL_REG, ctrl | S3_DUMP_RUN);
}
/* Goes round n words until s3_hw_stop(). */
static inline void s3_hw_play(uint32_t n, bool fast)
{
    const uint32_t ctrl = n | S3_PLAY_LOOP | (fast ? S3_PLAY_80M : 0u);
    reg_write(S3_DUMP_CTRL_REG, 0);
    reg_write(S3_PLAY_REG, ctrl);
    reg_write(S3_PLAY_REG, ctrl | S3_PLAY_RUN);
}
static inline void s3_hw_stop(void)
{
    reg_write(S3_DUMP_CTRL_REG, 0);
    reg_write(S3_PLAY_REG, 0);
    s3_hw_owner(0);
}
/* Lets the system's tick through, which would pile up otherwise. */
static inline void s3_hw_breathe(uint32_t *state)
{
    espiq_irq_restore(*state);
    __asm__ volatile("nop; nop; nop; nop");
    *state = espiq_irq_mask();
}
static inline uint32_t s3_hw_mask(void) { return espiq_irq_mask(); }
static inline void s3_hw_unmask(uint32_t state) { espiq_irq_restore(state); }
/* About a millisecond for the other tasks, and the interrupts. */
static inline void s3_hw_rest(uint32_t *state)
{
    espiq_irq_restore(*state);
    vTaskDelay(1);
    *state = espiq_irq_mask();
}
#else
#define S3_LOOP
uint32_t *s3_hw_bank(uint32_t b);
uint32_t s3_hw_cycles(void);
uint32_t s3_hw_index(void);
void s3_hw_owner(uint32_t owners);
void s3_hw_capture(void);
void s3_hw_play(uint32_t n, bool fast);
void s3_hw_stop(void);
void s3_hw_breathe(uint32_t *state);
void s3_hw_rest(uint32_t *state);
static inline uint32_t s3_hw_mask(void) { return 0; }
static inline void s3_hw_unmask(uint32_t state) { (void)state; }
#endif

#define S3_BREATH_CYCLES 12000u        /* only if so much time is left: a tick takes up to 3000 */

#endif
