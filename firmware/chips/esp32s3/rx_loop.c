/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The receiver's loop on core 1, interrupts masked: gap-free capture at 16 MSa/s (§3.3), two FIRs (§8.1), and the
 * samples straight into the payload of the transport's blocks.
 *
 * The engine goes round a ring of two turns. While it writes one turn into one bank, the other turn is filtered from
 * the other bank. Around the border both banks belong to the engine, so the change may happen anywhere in between. The
 * file lies in RAM completely (linker.lf).
 */
#include <string.h>

#include "engine_hw.h"
#include "kernels.h"
#include "rx.h"
#include "s3.h"

#define RING         S3_BANK_WORDS
#define TURN         S3_RX_TURN
#define TURN_CYCLES  (TURN * S3_RX_WORD_CYCLES)
#define BEFORE       32u               /* words before the border from which both banks belong to the engine */
#define BEHIND       8u                /* and behind it */
#define LATEST       8u                /* words before the border: both have to be handed over by then */
#define NEAR         16u               /* the clock is a few words exact */
#define CHUNK        256u              /* raw words per pass of the first filter */
#define KEEP         (S3_RX_FIRST_TAPS - S3_RX_FIRST_D)

/* Only core 1 uses these. */
static struct {
    uint32_t bank;                     /* the one the engine writes */
    uint32_t half;                     /* of the ring, being written: 0, 1 */
    uint32_t t_border;                 /* when the engine reaches the end of this half */
    uint32_t pos;                      /* inputs of the last filter from the next turn's start to the next sample */
    uint32_t index;                    /* of the next sample; runs since the first one that was good */
    uint32_t number;                   /* s3_rx_holds as last seen */
    uint32_t mute;                     /* turns whose samples are dropped, the current one included */
    uint32_t memory;                   /* turns until nothing of the past is left in the filters */
    uint32_t fill, room;               /* samples in the open frame, and until it is full */
    bool counting;                     /* index runs */
} s;

/* ---------- frames ---------- */

/* Gives the open frame away as it is; an empty one stays for later. */
static void S3_LOOP close_frame(void)
{
    if (s3_rx_open && s.fill) {
        s3_rx_open->n = (uint16_t)s.fill;
        /* The ring has room for every block there is; if not, the block is used again and its samples are missing. */
        if (espiq_spsc_put(&s3_rx_full, s3_rx_open)) s3_rx_open = NULL;
    }
    s.fill = s.room = 0;
}

/* Without an empty block the samples of a whole frame are dropped: the next one shows it by its index. */
static void S3_LOOP open_frame(void)
{
    if (!s3_rx_open) s3_rx_open = espiq_spsc_take(&s3_rx_empty);
    if (s3_rx_open) {
        s3_rx_open->index = s.index;
        s3_rx_open->first = (uint16_t)s.number;
    }
    s.fill = 0;
    s.room = s3_rx_cfg.frame_samples;
}

/* ---------- samples ---------- */

/* Samples whose window begins within the next inputs of the last filter. */
static inline uint32_t samples_within(uint32_t inputs)
{
    return s.pos < inputs ? (inputs - s.pos + s3_rx_cfg.d - 1u) / s3_rx_cfg.d : 0u;
}

static inline __attribute__((always_inline)) uint32_t to_ci8(int32_t v)
{
    v = (v + 64) >> 7;
    return (uint32_t)(v > 127 ? 127 : v < -128 ? -128 : v) & 0xffu;      /* the filter overshoots */
}

/* raw * 32, which is ci16; ci8 is raw / 4 */
static void S3_LOOP store(const int16_t *i, const int16_t *q, uint32_t n, espiq_block_t *b)
{
    if (s3_rx_cfg.ci8) {
        uint16_t *to = (uint16_t *)(void *)(b + 1) + s.fill;
        for (; n; n--) *to++ = (uint16_t)(to_ci8(*i++) | to_ci8(*q++) << 8);
    } else {
        uint32_t *to = (uint32_t *)(void *)(b + 1) + s.fill;
        for (; n; n--) *to++ = (uint32_t)(uint16_t)*i++ | (uint32_t)(uint16_t)*q++ << 16;
    }
}

/* One turn of raw words through the first filter, to the end of mid. Its scale is raw * 32: with its overshoot the
 * samples fit into 16 bits. */
static void S3_LOOP first_filter(const uint32_t *words, s3_rx_work_t *w)
{
    int16_t *to[2] = {w->mid[0] + s3_rx_cfg.taps, w->mid[1] + s3_rx_cfg.taps};
    for (uint32_t k = 0; k < TURN; k += CHUNK, words += CHUNK) {
        s3_unpack(words, w->raw[0] + KEEP, w->raw[1] + KEEP, CHUNK / 8u, w->unity);
        for (uint32_t r = 0; r < 2u; r++) {
            s3_dec8(w->raw[r], to[r], CHUNK / S3_RX_FIRST_D, w->first, 16);
            to[r] += CHUNK / S3_RX_FIRST_D;
            s3_shift(w->raw[r], w->raw[r] + CHUNK, KEEP / 8u);
        }
    }
}

static void S3_LOOP filter_turn(const uint32_t *words)
{
    s3_rx_work_t *const w = (s3_rx_work_t *)(void *)s3_work;
    const uint32_t taps = s3_rx_cfg.taps, d = s3_rx_cfg.d;
    first_filter(words, w);
    uint32_t left = samples_within(S3_RX_MID);
    if (s.mute) {
        s.mute--;
        if (s.counting) s.index += left;
        s.pos += left * d;
    } else {
        s.counting = true;
        while (left) {
            if (!s.room) open_frame();
            const uint32_t n = left < s.room ? left : s.room;
            if (s3_rx_open) {
                for (uint32_t r = 0; r < 2u; r++)
                    s3_dec(w->mid[r] + s.pos, w->out[r], n, w->last, taps, d, s3_rx_cfg.shift);
                store(w->out[0], w->out[1], n, s3_rx_open);
            }
            s.pos += n * d;
            s.index += n;
            left -= n;
            s.fill += n;
            s.room -= n;
            if (!s.room) close_frame();
        }
    }
    s.pos -= S3_RX_MID;
    for (uint32_t r = 0; r < 2u; r++) s3_shift(w->mid[r], w->mid[r] + S3_RX_MID, taps / 8u);
}

/* ---------- capture ---------- */

/* The samples before this turn were good, those of it are not. */
static void S3_LOOP interrupt_stream(uint32_t turns)
{
    close_frame();
    if (s.mute < turns) s.mute = turns;
}

/* The border is too near or gone. The engine goes on round its bank, so the newest turn before any later border is
 * complete: take the next one that can be reached and skip the turns in between. */
static void S3_LOOP skip_turns(uint32_t late)
{
    const uint32_t k = late / TURN_CYCLES + 1u, inputs = k * S3_RX_MID, lost = samples_within(inputs);
    interrupt_stream(s.memory);
    s.half ^= k & 1u;
    s.t_border += k * TURN_CYCLES;
    if (s.counting) s.index += lost;
    s.pos += lost * s3_rx_cfg.d;
    s.pos -= inputs;
    s3_rx_stats.cycles_total += (uint64_t)k * TURN_CYCLES;
    s3_rx_overruns = s3_rx_overruns + 1u;
}

/* Waits until the engine has passed this place of the ring, which is near. false: stop. */
static inline __attribute__((always_inline)) bool passed(uint32_t place)
{
    while (((s3_hw_index() - place) & (RING - 1u)) >= RING / 2u) {
        if (s3_core1_stop) return false;
        if ((int32_t)(s3_hw_cycles() - s.t_border) > (int32_t)TURN_CYCLES) {
            s3_rx_failed = true;
            return false;
        }
    }
    return true;
}

/* Waits for the border and exchanges the banks there. Returns the turn to filter, or NULL: stop. */
static const uint32_t *S3_LOOP exchange(void)
{
    for (;;) {
        const int32_t late = (int32_t)(s3_hw_cycles() - s.t_border) + (int32_t)(LATEST * S3_RX_WORD_CYCLES);
        if (late <= 0) break;
        skip_turns((uint32_t)late);
    }
    /* The index only shows the place in the ring, so it counts when the clock says that the border is near. */
    while ((int32_t)(s3_hw_cycles() - s.t_border) < -(int32_t)((BEFORE + NEAR) * S3_RX_WORD_CYCLES))
        if (s3_core1_stop) return NULL;
    const uint32_t border = s.half ? 0u : TURN;
    if (!passed((border - BEFORE) & (RING - 1u))) return NULL;
    s3_hw_owner(S3_OWNER_BOTH);
    if (!passed(border + BEHIND)) return NULL;
    s3_hw_owner(s.bank ? S3_OWNER_0 : S3_OWNER_1);
    const uint32_t *words = s3_hw_bank(s.bank) + s.half * TURN;
    s.bank ^= 1u;
    s.half ^= 1u;
    s.t_border += TURN_CYCLES;
    return words;
}

static void S3_LOOP start(void)
{
    s3_rx_work_t *const w = (s3_rx_work_t *)(void *)s3_work;
    memset(&s, 0, sizeof s);
    s.memory = (S3_RX_FIRST_TAPS / S3_RX_FIRST_D + s3_rx_cfg.taps + S3_RX_MID) / S3_RX_MID;    /* rounded up */
    s.mute = s.memory;
    memset(w->mid, 0, sizeof w->mid);
    memset(w->raw, 0, sizeof w->raw);
    s3_hw_stop();
    /* A core gets its vector unit with the first use, by an exception that is not meant for masked code. */
    s3_unpack(s3_hw_bank(0), w->out[0], w->out[1], 1, w->unity);
}

void S3_LOOP s3_rx_loop(void)
{
    start();
    uint32_t state = s3_hw_mask();
    s3_hw_owner(S3_OWNER_0);
    s3_hw_capture();
    s.t_border = s3_hw_cycles() + TURN_CYCLES;
    for (const uint32_t *words; (words = exchange());) {
        const uint32_t t0 = s3_hw_cycles(), number = s3_rx_holds;
        /* A tuning can be shorter than a turn: any new number means that this turn was disturbed. hold(false) comes
         * when the receiver has settled. */
        if (number != s.number || number & 1u) {
            interrupt_stream(1u + s.memory);
            s.number = number;
        }
        filter_turn(words);
        const uint32_t now = s3_hw_cycles(), busy = now - t0;
        s3_rx_stats.harvests++;
        s3_rx_stats.cycles_busy += busy;
        s3_rx_stats.cycles_total += TURN_CYCLES;
        if (busy > s3_rx_stats.cycles_max) s3_rx_stats.cycles_max = busy;
        if ((int32_t)(s.t_border - now) > (int32_t)S3_BREATH_CYCLES) s3_hw_breathe(&state);
    }
    s3_hw_stop();
    s3_hw_unmask(state);
    close_frame();
    s3_rx_stats.overruns = s3_rx_overruns;
}
