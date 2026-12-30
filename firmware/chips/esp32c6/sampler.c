/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md) */
#include "sampler.h"

#include "esp_rom_sys.h"
#include "espiq/platform.h"

/* A link of the chain as REGDMA reads it. Copy: from is the register, to the memory. Write: to_or_value, mask. */
typedef struct {
    uint32_t head;
    const void *next;
    uint32_t reg;
    uint32_t restore_or_value;
    uint32_t to_or_mask;
} link_t;
#define COPY(words) (words)
#define WRITE       (2u << 16)

#define CHAIN ((link_t *)(C6_RING_END))
#define LINKS (C6_GROUPS * (1u + C6_READINGS) + C6_GROUPS / C6_SEGMENT * 2u)
_Static_assert(C6_BLOCK1_START + C6_GROUPS * sizeof(c6_group_t) + LINKS * sizeof(link_t) <= C6_BLOCK3_START, "ring");

static link_t *add(link_t *l, uint32_t head, uint32_t reg, uint32_t value, uint32_t to)
{
    *l = (link_t){head, l + 1, reg, value, to};
    return l + 1;
}

void c6_sampler_init(void)
{
    link_t *l = CHAIN;
    for (uint32_t g = 0; g < C6_GROUPS; g++) {
        l = add(l, COPY(1), C6_PWM_TIMER0_STATUS_REG, 0, (uint32_t)&C6_RING[g].time);
        for (uint32_t k = 0; k < C6_READINGS; k++)
            l = add(l, COPY(2), C6_EST_SUM_REG, 0, (uint32_t)&C6_RING[g].sum[k]);
        if ((g + 1u) % C6_SEGMENT == 0) {          /* both writes are needed (§8.1) */
            l = add(l, WRITE, C6_EST_CTRL_REG, C6_EST_CTRL | C6_EST_ENABLE, 0xffffffffu);
            l = add(l, WRITE, C6_EST_CTRL_REG, C6_EST_CTRL | C6_EST_ENABLE | C6_EST_START, 0xffffffffu);
        }
    }
    l[-1].next = CHAIN;

    reg_write(C6_PCR_PWM_CONF_REG, 3);
    reg_write(C6_PCR_PWM_CONF_REG, 1);
    reg_set(C6_PCR_PWM_CLK_REG, C6_PCR_PWM_CLK_MASK, C6_PCR_PWM_CLK_160M);
    reg_write(C6_PWM_CLK_CFG_REG, 0);
    reg_write(C6_PWM_TIMER0_CFG0_REG, 0xffffu << 8);
    reg_write(C6_PWM_TIMER0_CFG1_REG, C6_PWM_TIMER0_RUN_UP);
}

uint32_t ESPIQ_HOT c6_sampler_start(void)
{
    for (c6_group_t *g = C6_RING; g < C6_RING_END; g++) g->time = C6_TIME_NONE;
    reg_set(C6_EST_MODE_REG, C6_EST_MODE_MASK, C6_EST_MODE);
    reg_write(C6_EST_CTRL_REG, C6_EST_CTRL | C6_EST_ENABLE);
    esp_rom_delay_us(1);
    reg_write(C6_EST_CTRL_REG, C6_EST_CTRL | C6_EST_ENABLE | C6_EST_START);

    reg_write(C6_PCR_REGDMA_CONF_REG, 3);
    reg_write(C6_PCR_REGDMA_CONF_REG, 1);
    reg_write(C6_REGDMA_CLK_REG, 1);
    reg_write(C6_REGDMA_LINK0_REG, (uint32_t)CHAIN);
    __asm__ volatile("fence rw,rw" ::: "memory");
    reg_write(C6_REGDMA_CONF_REG, C6_REGDMA_TO_MEMORY);
    reg_write(C6_REGDMA_CONF_REG, C6_REGDMA_TO_MEMORY | C6_REGDMA_START);
    esp_rom_delay_us(2);                           /* group 0 has its time by then */
    const uint32_t now = espiq_cycles(), timer = reg_read(C6_PWM_TIMER0_STATUS_REG);
    return now - ((timer - C6_RING[0].time) & 0xffffu);
}

/* A reset is the only way to end the chain. */
void c6_sampler_stop(void)
{
    reg_write(C6_PCR_REGDMA_CONF_REG, 3);
    reg_write(C6_PCR_REGDMA_CONF_REG, 0);
}

void c6_sampler_deinit(void)
{
    c6_sampler_stop();
    reg_set(C6_EST_CTRL_REG, C6_EST_ENABLE | C6_EST_START, 0);
    reg_write(C6_PCR_PWM_CONF_REG, 0);
}
