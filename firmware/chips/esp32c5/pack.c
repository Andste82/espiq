/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * BitScrambler in loopback between two DMA channels. The driver's own loopback function waits for an interrupt; here
 * the CPU goes on and looks at the descriptors instead: the receive channel hands each one back when it is full.
 */
#include "pack.h"

#include "chip_regs.h"
#include "driver/bitscrambler.h"
#include "esp_private/gdma.h"
#include "espiq/platform.h"
#include "hal/bitscrambler_ll.h"
#include "hal/bitscrambler_peri_select.h"
#include "hal/dma_types.h"

#define OUT_WORDS 256u       /* pairs per receive descriptor: the grain of c5_pack_ready() */
#define IN_WORDS  1008u      /* per transmit descriptor: at most 4095 bytes, a multiple of the burst */
#define BURST     64u        /* bytes; 32 cost 15.2 and 16 cost 18.2 cycles per word */
#define FLUSH     8u         /* raw words read beyond the last pair, to push it out of the program */
#define OUT_DESCS (C5_RING_WORDS / 2 / OUT_WORDS + 1)
#define IN_DESCS  (C5_RING_WORDS / IN_WORDS + 2)      /* one more where the ring wraps */

BITSCRAMBLER_PROGRAM(program, "pack");

static dma_descriptor_t in_desc[IN_DESCS], out_desc[OUT_DESCS];
static gdma_channel_handle_t in_chan, out_chan;
static bitscrambler_handle_t scrambler;
static uint32_t total, finished;    /* output words; descriptors */

bool c5_pack_init(void)
{
    /* The loopback occupies both directions; the program runs in the transmit one. */
    bitscrambler_handle_t other;
    bitscrambler_config_t cfg = {.dir = BITSCRAMBLER_DIR_RX, .attach_to = SOC_BITSCRAMBLER_ATTACH_I2S0};
    if (bitscrambler_new(&cfg, &other) != ESP_OK) return false;
    cfg.dir = BITSCRAMBLER_DIR_TX;
    bitscrambler_handle_t h;
    if (bitscrambler_new(&cfg, &h) != ESP_OK) return false;

    const gdma_channel_alloc_config_t alloc = {0};
    if (gdma_new_ahb_channel(&alloc, &in_chan, &out_chan) != ESP_OK) return false;
    const gdma_strategy_config_t strategy = {.auto_update_desc = true, .eof_till_data_popped = true};
    const gdma_transfer_config_t transfer = {.max_data_burst_size = BURST};
    gdma_channel_handle_t chans[] = {in_chan, out_chan};
    for (int k = 0; k < 2; k++)
        if (gdma_connect(chans[k], GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_I2S, 0)) != ESP_OK ||
            gdma_apply_strategy(chans[k], &strategy) != ESP_OK ||
            gdma_config_transfer(chans[k], &transfer) != ESP_OK)
            return false;

    if (bitscrambler_enable(h) != ESP_OK || bitscrambler_load_program(h, program) != ESP_OK) return false;
    bitscrambler_dev_t *hw = BITSCRAMBLER_LL_GET_HW(0);
    bitscrambler_ll_enable_loopback(hw, true);
    bitscrambler_ll_select_peripheral(hw, BITSCRAMBLER_DIR_RX, SOC_BITSCRAMBLER_ATTACH_I2S0);
    scrambler = h;
    return true;
}

static void set_desc(dma_descriptor_t *d, const uint32_t *buf, uint32_t words, bool last)
{
    d->buffer = (void *)(uintptr_t)buf;
    d->next = last ? NULL : d + 1;
    d->dw0.size = words * 4;
    d->dw0.length = words * 4;
    d->dw0.err_eof = 0;
    d->dw0.suc_eof = last;
    d->dw0.owner = 1;
}

void c5_pack_stop(void)
{
    if (!scrambler) return;
    gdma_reset(out_chan);
    gdma_reset(in_chan);
    bitscrambler_reset(scrambler);
    total = 0;
}

void c5_pack_start(const uint32_t *ring, uint32_t ring_words, uint32_t pos, uint32_t n, uint32_t *dst)
{
    c5_pack_stop();
    total = n / 2 + 1;
    finished = 0;
    dma_descriptor_t *d = in_desc;
    for (uint32_t left = n + FLUSH; left; d++) {
        uint32_t k = left < IN_WORDS ? left : IN_WORDS;
        if (k > ring_words - pos) k = ring_words - pos;
        left -= k;
        set_desc(d, ring + pos, k, !left);
        pos = pos + k == ring_words ? 0 : pos + k;
    }
    d = out_desc;
    for (uint32_t left = total; left; d++) {
        const uint32_t k = left < OUT_WORDS ? left : OUT_WORDS;
        left -= k;
        set_desc(d, dst, k, !left);
        d->dw0.suc_eof = 0;
        dst += k;
    }
    __asm__ volatile("fence rw,rw" ::: "memory");
    gdma_start(out_chan, (intptr_t)out_desc);
    gdma_start(in_chan, (intptr_t)in_desc);
    bitscrambler_start(scrambler);
}

uint32_t ESPIQ_HOT c5_pack_ready(void)
{
    while (finished * OUT_WORDS < total && !((volatile dma_descriptor_t *)&out_desc[finished])->dw0.owner) finished++;
    __asm__ volatile("fence rw,rw" ::: "memory");
    const uint32_t words = finished * OUT_WORDS < total ? finished * OUT_WORDS : total;
    return words ? 2 * (words - 1) : 0;
}
