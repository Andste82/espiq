/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The receiver's loop on core 1, interrupts masked: gap-free capture at 16 MSa/s (docs/HARDWARE-ACCESS-ESP32.md §3.3),
 * CIC, one or two FIRs, DC removal, and the samples straight into the payload of the transport's blocks.
 *
 * Time is counted in turns of 8064 raw words, 0.504 ms or 120 960 cycles. In every turn one of two banks is taken from
 * the capture engine, filtered, and given back with the next exchange. All of a turn's work has to fit into its time.
 * The file lies in RAM completely (linker.lf).
 */
#include "e32.h"
#include "rx.h"
#include "rx_hw.h"
#include "rx_kernels.h"

#define RING          E32_BANK_WORDS
#define TURN          E32_TURN_WORDS
#define TURN_CYCLES   (TURN * E32_WORD_CYCLES)
#define MARK          0xa5a0055au      /* not written by the engine yet */
/* The place of an exchange, relative to the plan: it can only be late. Both limits are multiples of 16, so that the CIC
 * finds whole blocks between the windows, also where the ring ends. */
#define BEFORE        16u
#define AFTER         48u
#define SEAM          (BEFORE + AFTER)
#define LATE_MAX      36u              /* the engine follows 2 to 4 words behind the exchange, a look takes 3 */
#define AHEAD         160u             /* room for a new plan and its markers after an overrun */
#define NEAR          64u              /* the clock is a few words exact */
#define RADIO_TURNS   2u               /* a tuned receiver has settled within one (§6); the other one is reserve */
#define GAIN_MEMORY   33u              /* after a change of the gain the mean goes on as if it had seen 32 samples */

/* Only core 1 uses these. */
static struct {
    /* capture */
    uint32_t owner_base;
    uint32_t up;                       /* the bank the engine writes: 0 lower, 1 upper */
    uint32_t plan;                     /* ring position of the next exchange */
    uint32_t t_last;                   /* when the index was at the last one, skipped ones included */
    e32_cic_t cic;
    /* output */
    uint32_t pos;                      /* inputs of the last filter from the next turn's start to the next sample */
    uint32_t index;                    /* of the next sample; runs since the first one that was good */
    uint32_t number;                   /* e32_rx_holds as last seen */
    uint32_t mute;                     /* turns whose samples are dropped, the current one included */
    uint32_t memory;                   /* turns until nothing of the past is left in the filters */
    bool learn;                        /* the first turn after that only finds the mean */
    uint8_t gains;                     /* e32_gain_changes as last seen */
    uint32_t gain_turns;               /* turns in which a changed gain still passes the filters */
    uint32_t seen;                     /* samples in the mean + 1, at most 2^dc_log2 */
    int32_t dc_i, dc_q;                /* mean << dc_log2 */
    uint32_t fill, room;               /* samples in the open frame, and until it is full */
    bool started;                      /* the first turn is over */
    bool counting;                     /* index runs */
} s;
static uint32_t seam[SEAM] __attribute__((aligned(4)));
/* The input of a filter: taps samples of history, then the turn. cic: of the only filter or the first of two. */
static int16_t cic_i[E32_TAPS_MAX + E32_TURN_CIC + 8u] __attribute__((aligned(4)));
static int16_t cic_q[E32_TAPS_MAX + E32_TURN_CIC + 8u] __attribute__((aligned(4)));
static int16_t mid_i[E32_TAPS_MAX + E32_LAST_MAX + 8u] __attribute__((aligned(4)));
static int16_t mid_q[E32_TAPS_MAX + E32_LAST_MAX + 8u] __attribute__((aligned(4)));
static uint32_t waste[E32_TURN_CIC / 7u + 1u];         /* samples nobody gets */

/* ---------- samples ---------- */

/* DC_CORR 2: v = y - mean; the mean follows with 1 / 2^dc_log2, at first faster, as the plain average of what it has
 * seen. The sum may wrap on the way, its result cannot: it lies between the old mean and y. */
static inline __attribute__((always_inline)) int32_t remove_dc(int32_t y, int32_t *acc, uint32_t log2, uint32_t rise)
{
    const int32_t v = y - (*acc >> log2);
    *acc = (int32_t)((uint32_t)*acc + ((uint32_t)v << rise));
    return v;
}

static inline __attribute__((always_inline)) int32_t limit(int32_t v, int32_t top)
{
    return v > top ? top : v < -top - 1 ? -top - 1 : v;
}

/* The FIR over the samples from x + pos on. */
static inline __attribute__((always_inline)) int32_t fir_at(const int16_t *x, uint32_t pos,
                                                            const int16_t set[2][E32_COEF_LEN], uint32_t quads,
                                                            uint32_t shift)
{
    const uint32_t odd = pos & 1u;                 /* the shifted set has four taps more */
    return e32_fir(x + (pos - odd), set[odd], quads + odd, shift);
}

/* The first of two filters over the whole turn. Its scale stays raw * 32: with their overshoot, the samples fit. */
static void E32_CORE1 first_filter(void)
{
    const uint32_t quads = e32_rx_cfg.first_taps / 4u, d = e32_rx_cfg.first_d;
    int16_t *i = mid_i + e32_rx_cfg.taps, *q = mid_q + e32_rx_cfg.taps;
    for (uint32_t pos = 0; pos < E32_TURN_CIC; pos += d) {
        *i++ = (int16_t)fir_at(cic_i, pos, e32_rx_first, quads, 16);
        *q++ = (int16_t)fir_at(cic_q, pos, e32_rx_first, quads, 16);
    }
}

/* n samples at one whole filter each, from input pos of the last filter on. y is raw * 512: ci16 is raw * 32, ci8
 * raw * 2. */
static inline __attribute__((always_inline)) void convert(uint32_t pos, uint32_t n, void *dst, bool ci8, bool dc)
{
    const uint32_t quads = e32_rx_cfg.taps / 4u, d = e32_rx_cfg.d, log2 = e32_rx_cfg.dc_log2, most = 1u << log2;
    const int16_t *const xi = e32_rx_cfg.first_taps ? mid_i : cic_i;
    const int16_t *const xq = e32_rx_cfg.first_taps ? mid_q : cic_q;
    int32_t dc_i = s.dc_i, dc_q = s.dc_q;
    uint32_t seen = s.seen;
    uint32_t *out16 = dst;
    uint16_t *out8 = dst;
    for (; n; n--, pos += d) {
        int32_t i = fir_at(xi, pos, e32_rx_last, quads, 12), q = fir_at(xq, pos, e32_rx_last, quads, 12);
        if (dc) {
            const uint32_t rise = log2 - (31u - (uint32_t)__builtin_clz(seen));
            i = remove_dc(i, &dc_i, log2, rise);
            q = remove_dc(q, &dc_q, log2, rise);
            if (seen < most) seen++;
        }
        if (ci8) {
            i = limit((i + 128) >> 8, 127);
            q = limit((q + 128) >> 8, 127);
            *out8++ = (uint16_t)((uint32_t)(i & 0xff) | (uint32_t)(q & 0xff) << 8);
        } else {
            i = limit((i + 8) >> 4, 32767);
            q = limit((q + 8) >> 4, 32767);
            *out16++ = (uint32_t)(i & 0xffff) | (uint32_t)q << 16;
        }
    }
    s.dc_i = dc_i;
    s.dc_q = dc_q;
    s.seen = seen;
}

static void E32_CORE1 __attribute__((noinline)) convert16(uint32_t pos, uint32_t n, void *dst, bool dc)
{
    if (dc) convert(pos, n, dst, false, true);
    else convert(pos, n, dst, false, false);
}

static void E32_CORE1 __attribute__((noinline)) convert8(uint32_t pos, uint32_t n, void *dst, bool dc)
{
    if (dc) convert(pos, n, dst, true, true);
    else convert(pos, n, dst, true, false);
}

/* ---------- frames ---------- */

/* Gives the open frame away as it is; an empty one stays for later. */
static void E32_CORE1 close_frame(void)
{
    if (e32_rx_open && s.fill) {
        e32_rx_open->n = (uint16_t)s.fill;
        /* The ring has room for every block there is; if not, the block is used again and its samples are missing. */
        if (espiq_spsc_put(&e32_rx_full, e32_rx_open)) e32_rx_open = NULL;
    }
    s.fill = s.room = 0;
}

/* Without an empty block the samples of a whole frame are dropped: the next one shows it by its index. */
static void E32_CORE1 open_frame(void)
{
    if (!e32_rx_open) e32_rx_open = espiq_spsc_take(&e32_rx_empty);
    if (e32_rx_open) {
        e32_rx_open->index = s.index;
        e32_rx_open->first = (uint16_t)s.number;
    }
    s.fill = 0;
    s.room = e32_rx_cfg.frame_samples;
}

/* Samples whose window begins within the next inputs of the last filter. */
static inline uint32_t samples_within(uint32_t inputs)
{
    return s.pos < inputs ? (inputs - s.pos + e32_rx_cfg.d - 1u) / e32_rx_cfg.d : 0u;
}

/* The end of this turn is the next one's history. taps is a multiple of 4; turn can be odd, so no words. Upwards,
 * because the two may overlap. */
static void E32_CORE1 keep_history(int16_t *x, uint32_t turn, uint32_t taps)
{
    for (const int16_t *f = x + turn, *const end = f + taps; f != end; f += 4, x += 4) {
        const int16_t a = f[0], b = f[1], c = f[2], d = f[3];     /* all loads first: no wait */
        x[0] = a;
        x[1] = b;
        x[2] = c;
        x[3] = d;
    }
}

static void E32_CORE1 filter_turn(void)
{
    if (e32_rx_cfg.first_taps) {
        first_filter();
        keep_history(cic_i, E32_TURN_CIC, e32_rx_cfg.first_taps);
        keep_history(cic_q, E32_TURN_CIC, e32_rx_cfg.first_taps);
    }
    uint32_t left = samples_within(e32_rx_cfg.turn);
    const bool ci8 = e32_rx_cfg.ci8, dc = e32_dc_mode == 2;
    if (!dc) s.dc_i = s.dc_q = 0, s.seen = 1;
    if (s.mute) {
        s.mute--;
        if (s.counting) s.index += left;
        s.pos += left * e32_rx_cfg.d;
    } else {
        const bool learn = s.learn;
        s.learn = false;
        if (!learn) s.counting = true;
        if (s.gain_turns) {
            s.gain_turns--;
            if (s.seen > GAIN_MEMORY) s.seen = GAIN_MEMORY;
        }
        while (left) {
            if (!learn && !s.room) open_frame();
            const uint32_t n = learn || left < s.room ? left : s.room;
            uint8_t *dst = learn || !e32_rx_open ? (uint8_t *)waste
                                                 : (uint8_t *)(e32_rx_open + 1) + (s.fill << (ci8 ? 1 : 2));
            if (ci8) convert8(s.pos, n, dst, dc);
            else convert16(s.pos, n, dst, dc);
            s.pos += n * e32_rx_cfg.d;
            if (s.counting) s.index += n;
            left -= n;
            if (learn) continue;
            s.fill += n;
            s.room -= n;
            if (!s.room) close_frame();
        }
    }
    s.pos -= e32_rx_cfg.turn;
    keep_history(e32_rx_cfg.first_taps ? mid_i : cic_i, e32_rx_cfg.turn, e32_rx_cfg.taps);
    keep_history(e32_rx_cfg.first_taps ? mid_q : cic_q, e32_rx_cfg.turn, e32_rx_cfg.taps);
}

/* ---------- capture ---------- */

static void E32_CORE1 set_marks(uint32_t *bank, uint32_t plan)
{
    for (uint32_t k = 0; k < SEAM; k++) bank[(plan - BEFORE + k) & (RING - 1u)] = MARK;
}

/* Core 1 came too late for the planned exchange by more than the window covers. The engine has begun to overwrite its
 * bank, but the newest turn before any later place is always complete: plan the next one that can be reached, and skip
 * the turns in between. */
static void E32_CORE1 skip_turns(uint32_t elapsed)
{
    uint32_t k = 0;
    do k++; while ((k + 1u) * TURN_CYCLES < elapsed + AHEAD * E32_WORD_CYCLES);
    s.plan = (s.plan + k * TURN) & (RING - 1u);
    s.t_last += k * TURN_CYCLES;
    set_marks(e32_hw_bank(s.up ^ 1u), s.plan);
    const uint32_t inputs = k * e32_rx_cfg.turn, lost = samples_within(inputs);
    if (s.counting) s.index += lost;
    s.pos += lost * e32_rx_cfg.d;
    s.pos -= inputs;
    e32_rx_stats.cycles_total += (uint64_t)k * TURN_CYCLES;
}

/* The samples before this turn were good, those of it are not. */
static void E32_CORE1 interrupt_stream(uint32_t turns)
{
    close_frame();
    if (s.mute < turns) s.mute = turns;
}

/* Waits for the place of the exchange and exchanges the banks. Returns the bank to filter, or NULL: stop. */
static const uint32_t *E32_CORE1 exchange(void)
{
    for (;;) {
        const int32_t elapsed = (int32_t)(e32_hw_cycles() - s.t_last);     /* negative after a skip */
        if (elapsed <= (int32_t)(TURN_CYCLES + LATE_MAX * E32_WORD_CYCLES)) break;
        skip_turns((uint32_t)elapsed);
        e32_rx_overruns = e32_rx_overruns + 1u;
        interrupt_stream(s.memory);
    }
    /* The index only shows the place in the ring, so it counts when the clock says that the place is near. Two looks: a
     * DPORT read of the other core can spoil one (erratum CPU-3.10). */
    for (uint32_t reached = 0; reached < 2;) {
        if (e32_core1_stop) return NULL;
        const int32_t elapsed = (int32_t)(e32_hw_cycles() - s.t_last);
        if (elapsed < (int32_t)(TURN_CYCLES - NEAR * E32_WORD_CYCLES)) continue;
        reached = ((e32_hw_index() - s.plan) & (RING - 1u)) < RING / 2u ? reached + 1u : 0u;
        if (elapsed > (int32_t)(2u * TURN_CYCLES)) {
            e32_rx_failed = true;
            return NULL;
        }
    }
    e32_hw_owner(s.owner_base, s.up ? E32_BANKS_LOWER : E32_BANKS_UPPER);
    s.t_last += TURN_CYCLES;
    const uint32_t *bank = e32_hw_bank(s.up);
    s.up ^= 1u;
    return bank;
}

/* The CIC over n words of a bank from ring position a on; both multiples of 16. */
static void E32_CORE1 filter_part(const uint32_t *bank, uint32_t a, uint32_t n, uint32_t *at)
{
    const uint32_t first = n < RING - a ? n : RING - a;
    e32_cic16(&s.cic, bank + a, first / E32_CIC_R, cic_i + *at, cic_q + *at);
    *at += first / E32_CIC_R;
    if (n == first) return;
    e32_cic16(&s.cic, bank, (n - first) / E32_CIC_R, cic_i + *at, cic_q + *at);
    *at += (n - first) / E32_CIC_R;
}

static void E32_CORE1 take_turn(uint32_t *bank)
{
    const uint32_t from = s.plan - TURN;
    /* Around the last exchange the words before it lie in the other bank and were saved; the first word that is no mark
     * shows where this bank begins. */
    uint32_t k = 0;
    while (k < SEAM && bank[(from - BEFORE + k) & (RING - 1u)] == MARK) k++;
    if (k == SEAM && s.started) {              /* the engine followed later than the window lasts */
        e32_rx_overruns = e32_rx_overruns + 1u;
        interrupt_stream(s.memory);
    } else if (k > BEFORE && k - BEFORE > e32_rx_stats.words_max) {
        e32_rx_stats.words_max = k - BEFORE;
    }
    s.started = true;
    for (; k < SEAM; k++) seam[k] = bank[(from - BEFORE + k) & (RING - 1u)];
    uint32_t at = e32_rx_cfg.first_taps ? e32_rx_cfg.first_taps : e32_rx_cfg.taps;
    filter_part(seam, 0, SEAM, &at);
    filter_part(bank, (from + AFTER) & (RING - 1u), TURN - SEAM, &at);
    for (k = 0; k < SEAM; k++) seam[k] = bank[(s.plan - BEFORE + k) & (RING - 1u)];
    s.plan = (s.plan + TURN) & (RING - 1u);
    set_marks(bank, s.plan);                   /* for this bank's next turn */
}

static void E32_CORE1 start(void)
{
    s.up = 0;
    s.plan = TURN;
    s.cic = (e32_cic_t){0, 0};
    s.pos = s.index = s.number = 0;
    const uint32_t span = e32_rx_cfg.first_taps + e32_rx_cfg.taps * e32_rx_cfg.first_d;
    s.memory = (span + E32_TURN_CIC) / E32_TURN_CIC;               /* one CIC output more, rounded up */
    s.mute = 1u + RADIO_TURNS + s.memory;
    s.learn = true;
    s.gains = e32_gain_changes;
    s.gain_turns = 0;
    s.seen = 1;
    s.dc_i = s.dc_q = 0;
    s.fill = s.room = 0;
    s.started = s.counting = false;
    for (uint32_t k = 0; k < E32_TAPS_MAX; k++) cic_i[k] = cic_q[k] = mid_i[k] = mid_q[k] = 0;
    s.owner_base = e32_owner_base();
    e32_hw_owner(s.owner_base, E32_BANKS_CPU);
    set_marks(e32_hw_bank(1), s.plan);
    e32_hw_owner(s.owner_base, E32_BANKS_LOWER);
    e32_hw_start();
    uint32_t a, b;
    do {
        a = e32_hw_index();
        b = e32_hw_index();
    } while (b - a > 16u);
    s.t_last = e32_hw_cycles() - b * E32_WORD_CYCLES;
}

void E32_CORE1 e32_rx_loop(void)
{
    start();
    for (const uint32_t *bank; (bank = exchange());) {
        const uint32_t t0 = e32_hw_cycles(), number = e32_rx_holds;
        const uint8_t gains = e32_gain_changes;
        /* A tuning can be shorter than a turn: any new number means that this turn was disturbed. */
        if (number != s.number || number & 1u) {
            interrupt_stream(1u + RADIO_TURNS + s.memory);
            s.number = number;
            s.learn = true;
            s.seen = 1;
        }
        if (gains != s.gains) {
            s.gains = gains;
            s.gain_turns = s.memory + 1u;
        }
        take_turn((uint32_t *)bank);
        filter_turn();
        const uint32_t busy = e32_hw_cycles() - t0;
        e32_rx_stats.harvests++;
        e32_rx_stats.cycles_busy += busy;
        e32_rx_stats.cycles_total += TURN_CYCLES;
        if (busy > e32_rx_stats.cycles_max) e32_rx_stats.cycles_max = busy;
    }
    close_frame();
    e32_rx_stats.overruns = e32_rx_overruns;
    e32_hw_stop();
    e32_hw_owner(s.owner_base, E32_BANKS_CPU);
}
