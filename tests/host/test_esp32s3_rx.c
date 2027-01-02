/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * The receiver of the ESP32-S3 (firmware/chips/esp32s3/rx.c, rx_loop.c) on a simulated capture engine with its banks.
 * The reference filters the whole input in one piece, so it knows nothing of banks, turns and frames: every sample the
 * receiver delivers has to equal the reference at its index, whatever happened before.
 */
#include <math.h>
#include <string.h>

#include "chip_regs.h"
#include "engine_hw.h"
#include "kernels.h"
#include "rx.h"
#include "s3.h"
#include "test.h"

#define PI 3.14159265358979323846
#define TURNS_MAX 240u
#define TURN_CYCLES (S3_RX_TURN * S3_RX_WORD_CYCLES)
#define POOL 76u

/* ---------- parts of the chip that are not under test ---------- */

volatile bool s3_core1_stop;
static uint8_t filter;
bool s3_core1_busy(void) { return false; }
void s3_core1_run(void (*job)(void)) { CHECK(job == s3_rx_loop); s3_core1_stop = false; }
void s3_core1_join(uint32_t limit_us) { (void)limit_us; s3_core1_stop = true; }
void s3_set_filter(uint8_t code) { filter = code; }
void esp_rom_delay_us(uint32_t us) { (void)us; }

/* ---------- the simulated engine ---------- */

static uint32_t (*signal_at)(uint32_t w);
static struct {
    uint64_t now, begin;               /* cycles */
    uint64_t word;                     /* next one to be written */
    uint32_t owner;
    bool runs, dead;
    uint32_t turns, turns_end;
    uint32_t calls;                    /* of the cycle counter since the exchange */
    uint32_t load;                     /* cycles of the current turn's work */
    uint64_t bad_from, bad_to;         /* words while the receiver is tuned */
} sim;
static uint32_t banks[2][S3_BANK_WORDS];
static uint32_t rnd_state;
static void (*each_turn)(void);        /* core 0 */

static uint32_t rnd(void)
{
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return rnd_state >> 8;
}

static uint32_t hash(uint32_t x)
{
    x = (x ^ x >> 15) * 0x2c1b3c6du;
    x = (x ^ x >> 12) * 0x297a2d39u;
    return x ^ x >> 15;
}

static void advance(uint32_t cycles)
{
    sim.now += cycles;
    if (!sim.runs || sim.dead) return;
    for (const uint64_t end = (sim.now - sim.begin) / S3_RX_WORD_CYCLES; sim.word < end; sim.word++) {
        const uint32_t w = (uint32_t)sim.word, at = w % S3_BANK_WORDS;
        const uint32_t v = sim.word >= sim.bad_from && sim.word < sim.bad_to ? hash(w ^ 0x55555555u) : signal_at(w);
        for (uint32_t b = 0; b < 2u; b++) if (sim.owner & 1u << b) banks[b][at] = v;
    }
}

uint32_t *s3_hw_bank(uint32_t b) { return banks[b]; }
uint32_t s3_hw_index(void) { advance(20 + rnd() % 20u); return (uint32_t)(sim.word % S3_BANK_WORDS); }

uint32_t s3_hw_cycles(void)
{
    if (sim.runs && ++sim.calls == 2) advance(sim.load);       /* the turn's work, in one piece */
    advance(2);
    return (uint32_t)sim.now;
}

/* What the processor may read is checked: the turn taken has to lie in a bank that the engine does not own. */
void s3_hw_owner(uint32_t owners)
{
    advance(20);
    const bool handed = sim.runs && sim.owner == S3_OWNER_BOTH && owners != S3_OWNER_BOTH;
    sim.owner = owners;
    if (!handed) return;
    sim.calls = 0;
    sim.load = 50000u + rnd() % 25000u;
    if (++sim.turns >= sim.turns_end) s3_core1_stop = true;
    each_turn();
}

void s3_hw_capture(void)
{
    sim.runs = true;
    sim.begin = sim.now + 30;
    sim.word = 0;
    advance(30);
}

void s3_hw_play(uint32_t n, bool fast) { (void)n; (void)fast; CHECK(false); }
void s3_hw_stop(void) { sim.runs = false; sim.owner = 0; }
void s3_hw_breathe(uint32_t *state) { (void)state; advance(rnd() % 3000u); }

/* ---------- reference ---------- */

static int16_t mid[2][TURNS_MAX * S3_RX_MID];          /* [k]: windows that end before word 8 (k + 1) */
static uint32_t turns_made;

static void make_reference(uint32_t turns)
{
    static int16_t raw[2][TURNS_MAX * S3_RX_TURN + 32u];
    CHECK(turns <= TURNS_MAX);
    turns_made = turns;
    memset(raw, 0, sizeof raw);
    const s3_rx_work_t *const work = (const s3_rx_work_t *)(const void *)s3_work;
    for (uint32_t k = 0; k < turns * S3_RX_TURN; k++) {
        const uint32_t v = signal_at(k);
        raw[0][24u + k] = (int16_t)(((int32_t)(v << 12) >> 22) * 64);
        raw[1][24u + k] = (int16_t)(((int32_t)(v << 22) >> 22) * 64);
    }
    for (uint32_t r = 0; r < 2u; r++) for (uint32_t k = 0; k < turns * S3_RX_MID; k++) {
        int64_t sum = 0;
        for (uint32_t j = 0; j < S3_RX_FIRST_TAPS; j++) sum += (int32_t)raw[r][8u * k + j] * work->first[j];
        sum >>= 16;
        CHECK(sum >= -32768 && sum <= 32767);          /* s3_dec8() does not limit */
        mid[r][k] = (int16_t)sum;
    }
}

static int32_t reference(uint32_t rail, uint32_t index)
{
    const s3_rx_work_t *const work = (const s3_rx_work_t *)(const void *)s3_work;
    const int64_t from = (int64_t)index * s3_rx_cfg.d - s3_rx_cfg.taps;
    int64_t sum = 0;
    for (uint32_t j = 0; j < s3_rx_cfg.taps; j++)
        if (from + j >= 0) sum += (int32_t)mid[rail][from + j] * work->last[j];
    const int32_t v = s3_limit16(sum >> s3_rx_cfg.shift);
    if (!s3_rx_cfg.ci8) return v;
    return (v + 64) >> 7 > 127 ? 127 : (v + 64) >> 7 < -128 ? -128 : (v + 64) >> 7;
}

/* ---------- core 0 ---------- */

static struct { espiq_block_t head; uint8_t payload[1024 + 8]; } blocks[POOL];
static espiq_block_t *spare[POOL];
static uint32_t n_spare;
static struct {
    uint64_t next;                     /* index behind the last sample received */
    uint32_t samples, gaps, lost, largest, full_max;
    uint16_t number;                   /* of the last block */
    uint32_t base;                     /* samples before number 0: the filters fill */
    bool seen;
    uint32_t paused;                   /* turns core 0 sleeps */
} got;
static const espiq_rx_frames_t *engine;

static void check_block(espiq_block_t *b)
{
    const uint8_t *p = (const uint8_t *)(b + 1);
    CHECK(b->n <= s3_rx_cfg.frame_samples);
    if (!got.seen) CHECK_EQ(b->index, 0);
    else {
        const uint32_t gap = b->index - (uint32_t)got.next;
        CHECK(gap < 1u << 20);
        if (gap) got.gaps++;
        got.lost += gap;
        if (gap > got.largest) got.largest = gap;
    }
    got.seen = true;
    got.next = b->index + b->n;
    got.samples += b->n;
    got.number = b->first;
    CHECK(!(b->first & 1u));
    int wrong = 0;
    for (uint32_t k = 0; k < b->n; k++) for (uint32_t r = 0; r < 2u; r++) {
        int16_t v;
        if (s3_rx_cfg.ci8) v = (int8_t)p[2u * k + r];
        else memcpy(&v, p + 4u * k + 2u * r, 2);
        wrong += v != reference(r, got.base + b->index + k);
    }
    CHECK_EQ(wrong, 0);
}

static void core0(void)
{
    if (got.paused) { got.paused--; return; }
    uint32_t n = 0;
    for (espiq_block_t *b; (b = engine->take()); n++) {
        check_block(b);
        memset(b + 1, 0x77, 1024);
        spare[n_spare++] = b;
    }
    if (n > got.full_max) got.full_max = n;
    while (n_spare && engine->give(spare[n_spare - 1u])) n_spare--;
}

static void begin(uint32_t num, uint32_t den, uint8_t format, uint32_t frame, uint32_t turns)
{
    const espiq_profile_t p = {.rate_num = num, .rate_den = den};
    const espiq_rx_frames_cfg_t cfg = {.format = format, .frame_samples = (uint16_t)frame};
    memset(&sim, 0, sizeof sim);
    memset(&got, 0, sizeof got);
    memset(banks, 0x5a, sizeof banks);
    sim.now = 0xfff00000u;                     /* the counter wraps during the test */
    sim.bad_from = sim.bad_to = ~0ull;
    sim.turns_end = turns;
    each_turn = core0;
    n_spare = 0;
    for (uint32_t k = 0; k < POOL; k++) spare[n_spare++] = &blocks[k].head;
    CHECK_EQ(engine->start(&p, &cfg), ESPIQ_OK);
    CHECK_EQ(filter, S3_FILTER_STREAM);
    const uint32_t memory = (4u + s3_rx_cfg.taps + S3_RX_MID) / S3_RX_MID;
    got.base = (memory * S3_RX_MID + s3_rx_cfg.d - 1u) / s3_rx_cfg.d;
}

static void end(void)
{
    uint32_t left = 0;
    engine->stop();
    core0();                                   /* the full ones that are still to come */
    for (espiq_block_t *b; (b = engine->reclaim());) left++;
    CHECK_EQ(left + n_spare, POOL);            /* every block came back */
    CHECK_EQ(sim.owner, 0);
}

/* ---------- signals ---------- */

/* Noise and a tone; the bits above the sample are random. */
static uint32_t sig_mixed(uint32_t w)
{
    const uint32_t r = hash(w);
    const int32_t i = (int32_t)(r & 127u) - 64 + (int32_t)(300 * cos(2 * PI * 3000 / 16e6 * w));
    const int32_t q = (int32_t)(r >> 7 & 127u) - 64 + (int32_t)(300 * sin(2 * PI * 3000 / 16e6 * w));
    return (uint32_t)(q & 1023) | (uint32_t)(i & 1023) << 10 | (r & 0xfff00000u);
}
static uint32_t sig_zero(uint32_t w) { return hash(w) & 0xfff00000u; }
/* The worst input: both rails jump between the limits of the converter. */
static uint32_t sig_full(uint32_t w) { return w / 20000u & 1u ? 0x200u << 10 | 0x1ffu : 0x1ffu << 10 | 0x200u; }

static const struct { uint32_t num, den, format, frame; } rates[] = {
    {62500, 3, ESPIQ_FMT_CI16, 256},  {125000, 3, ESPIQ_FMT_CI8, 512},  {62500, 1, ESPIQ_FMT_CI16, 256},
    {250000, 3, ESPIQ_FMT_CI16, 256}, {125000, 1, ESPIQ_FMT_CI8, 512},  {500000, 3, ESPIQ_FMT_CI16, 256},
    {250000, 1, ESPIQ_FMT_CI8, 512},  {1000000, 3, ESPIQ_FMT_CI8, 512}, {400000, 1, ESPIQ_FMT_CI8, 512},
    {500000, 3, ESPIQ_FMT_CI8, 37},
};
#define N_RATES (sizeof rates / sizeof rates[0])
#define BEGIN(r, turns) begin(rates[r].num, rates[r].den, (uint8_t)rates[r].format, rates[r].frame, turns)
#define PER_TURN (S3_RX_MID / s3_rx_cfg.d + 1u)

/* ---------- tests ---------- */

static void test_gap_free(void)
{
    for (uint32_t r = 0; r < N_RATES; r++) {
        BEGIN(r, 60);
        s3_rx_loop();
        end();
        CHECK_EQ(got.gaps, 0);
        CHECK_EQ(s3_rx_overruns, 0);
        CHECK_EQ(s3_rx_stats.harvests, 60);
        const double want = 56.0 * S3_RX_MID / s3_rx_cfg.d;
        CHECK(got.samples >= want - rates[r].frame && got.samples <= want + 4.0 * PER_TURN);
    }
}

static uint32_t stall_at, stall_cycles;
static void core0_stall(void)
{
    core0();
    if (sim.turns == stall_at) sim.load = stall_cycles;
}

static void test_overrun(void)
{
    for (uint32_t r = 0; r < N_RATES; r++)
        for (uint32_t k = 0; k < 12; k++) {
            BEGIN(r, 50);
            each_turn = core0_stall;
            stall_at = 20u + k % 3u;
            stall_cycles = TURN_CYCLES + 3000u + k * 45000u;           /* up to five turns */
            s3_rx_loop();
            CHECK_EQ(s3_rx_stats.overruns, 1);
            end();
            CHECK_EQ(got.gaps, 1);
            const uint32_t missed = stall_cycles / TURN_CYCLES;
            CHECK(got.largest + 2u >= missed * (PER_TURN - 1u));
            CHECK(got.largest <= (missed + 5u) * PER_TURN);
        }
}

static void test_starved(void)
{
    for (uint32_t r = 5; r < 9; r++) {
        BEGIN(r, 230);
        core0();                               /* hands out the empty blocks */
        got.paused = 34u * rates[r].frame * s3_rx_cfg.d / S3_RX_MID + 10u;     /* 33 blocks gone */
        const bool over = got.paused < 200u;
        s3_rx_loop();
        CHECK_EQ(s3_rx_overruns, 0);
        end();
        if (!over) continue;
        CHECK_EQ(got.full_max, S3_RX_EMPTY);
        CHECK_EQ(got.gaps, 1);
        CHECK_EQ(got.lost % rates[r].frame, 0);
    }
}

static uint32_t holds_at[2], hold_longer;
static void core0_tune(void)
{
    core0();
    for (uint32_t k = 0; k < 2u; k++) {
        if (sim.turns == holds_at[k]) {
            engine->hold(true);
            sim.bad_from = sim.word + rnd() % 3000u;             /* during the turn's work */
            sim.bad_to = sim.bad_from + (hold_longer ? 2u * S3_RX_TURN : 2000u);
        }
        if (sim.turns == holds_at[k] + (hold_longer ? 3u : 1u)) CHECK_EQ(engine->hold(false), 2 * (k + 1u));
    }
}

static void test_tune(void)
{
    for (uint32_t r = 0; r < N_RATES; r++)
        for (hold_longer = 0; hold_longer < 2; hold_longer++) {
            BEGIN(r, 80);
            each_turn = core0_tune;
            holds_at[0] = 25;
            holds_at[1] = 50;
            s3_rx_loop();
            each_turn = core0;
            end();
            CHECK_EQ(got.number, 4);
            CHECK_EQ(got.gaps, 2);
            CHECK_EQ(s3_rx_overruns, 0);
            CHECK(got.largest <= (6u + 3u * hold_longer) * PER_TURN);
        }
}

static void core0_dies(void)
{
    core0();
    if (sim.turns == 20) sim.dead = true;
}

static void test_dead_engine(void)
{
    BEGIN(3, 60);
    each_turn = core0_dies;
    s3_rx_loop();
    uint32_t overruns;
    CHECK_EQ(engine->status(&overruns), ESPIQ_ERR_HW);
    sim.turns = 0;
    each_turn = core0;
    end();
}

static void test_bad_arguments(void)
{
    const espiq_rx_frames_cfg_t cfg = {.format = ESPIQ_FMT_CI16, .frame_samples = 256}, none = {0};
    const espiq_profile_t odd = {.rate_num = 300000, .rate_den = 1}, good = {.rate_num = 250000, .rate_den = 3};
    CHECK_EQ(engine->start(&odd, &cfg), ESPIQ_ERR_NOT_SUPPORTED);
    CHECK_EQ(engine->start(&good, &none), ESPIQ_ERR_NOT_SUPPORTED);
}

int main(void)
{
    engine = s3_rx_engine.frames;
    BEGIN(0, 1);                               /* the coefficients for the reference */
    signal_at = sig_mixed;
    make_reference(TURNS_MAX);
    RUN(test_gap_free);
    RUN(test_overrun);
    RUN(test_starved);
    RUN(test_tune);
    RUN(test_dead_engine);
    RUN(test_bad_arguments);
    signal_at = sig_zero;
    make_reference(70);
    RUN(test_gap_free);
    signal_at = sig_full;
    make_reference(70);
    RUN(test_gap_free);
    return test_summary();
}
