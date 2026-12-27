/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * The queue of output frames: order, both memories, every payload size, nothing lost or kept. */
#include <string.h>

#include "espiq/frame.h"
#include "espiq/proto.h"
#include "frame_out.h"
#include "test.h"

#define FAST  (16u * (ESPIQ_FO_HEADROOM + 1048u))      /* 16 frames of 1024 bytes */
#define SPILL 65536u

static _Alignas(8) uint8_t fast[FAST], spill[SPILL];

static uint32_t rng = 1;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

static bool in_fast(bloc_handle_t b) { return (uint8_t *)b >= fast && (uint8_t *)b < fast + FAST; }

/* A frame as the transport makes it: payload full of the number, header in front, CRC room behind. */
static bool send(uint8_t kind, uint32_t number, uint32_t payload)
{
    size_t cap;
    bloc_handle_t b = espiq_fo_alloc(kind, &cap);
    if (!b) return false;
    if (cap < payload) { CHECK(!"buffer too small"); bloc_release(b); return false; }
    CHECK_EQ((uintptr_t)bloc_data(b) % 8, 0);
    memset(bloc_data(b), (int)(number & 0xff), payload + ESPIQ_PCRC_LEN);
    CHECK_EQ(bloc_set_len(b, (bloc_size_t)(payload + ESPIQ_PCRC_LEN)), BLOC_OK);
    CHECK_EQ(bloc_add_header(b, ESPIQ_HDR_LEN), BLOC_OK);
    memset(bloc_data(b), kind, ESPIQ_HDR_LEN);
    memcpy(bloc_data(b), &number, 4);
    espiq_fo_put(kind, b);
    return true;
}

/* Takes the next frame, checks that every byte survived the wait, and returns its number. */
static uint32_t take(uint8_t *kind)
{
    bloc_handle_t b = espiq_fo_next();
    if (!b) { CHECK(!"queue empty"); return ~0u; }
    const uint8_t *p = bloc_data(b);
    uint32_t number, bad = 0;
    memcpy(&number, p, 4);
    *kind = p[4];
    for (uint32_t k = ESPIQ_HDR_LEN; k < bloc_len(b); k++) bad += p[k] != (number & 0xff);
    CHECK_EQ(bad, 0);
    CHECK_EQ(bloc_release(b), BLOC_OK);
    return number;
}

static uint32_t fill(uint32_t payload)
{
    uint32_t n = 0;
    while (send(ESPIQ_KIND_DATA, n, payload)) n++;
    return n;
}

static void test_order(void)
{
    CHECK(espiq_fo_init(fast, FAST, spill, SPILL, 1024));
    static uint32_t next_in[2], next_out[2];
    uint32_t held = 0, spilled = 0;
    for (int step = 0; step < 200000; step++) {
        if (rnd() % 1000 < (step / 5000 % 2 ? 600u : 400u)) {      /* the queue fills and empties in turn */
            const uint32_t r = rnd() % 20;
            const uint8_t kind = r == 0 ? ESPIQ_KIND_RSP : r == 1 ? ESPIQ_KIND_SINFO : r == 2 ? ESPIQ_KIND_LOG
                                                                                              : ESPIQ_KIND_DATA;
            const bool rsp = kind == ESPIQ_KIND_RSP;
            if (send(kind, next_in[rsp], kind == ESPIQ_KIND_DATA || rsp ? 1024 : 80)) { next_in[rsp]++; held++; }
            spilled += held > 30;
        } else if (held) {
            uint8_t kind;
            const bool rsp_waits = next_in[1] != next_out[1];
            const uint32_t number = take(&kind);
            CHECK_EQ(kind == ESPIQ_KIND_RSP, rsp_waits);
            /* a report into full memory drops the oldest DATA */
            CHECK(number == next_out[rsp_waits] || (!rsp_waits && number > next_out[0]));
            held -= number - next_out[rsp_waits];
            next_out[rsp_waits] = number + 1;
            held--;
        }
    }
    CHECK(spilled > 1000);
    while (espiq_fo_waiting()) { uint8_t kind; take(&kind); }
    CHECK(!espiq_fo_next());
}

/* The host does not read: every report still finds room, and the last one arrives. */
static void test_reports_when_full(void)
{
    CHECK(espiq_fo_init(fast, FAST, spill, SPILL, 1024));
    const uint32_t n = fill(1024);
    for (uint32_t k = 0; k < 40; k++) {
        CHECK(send(ESPIQ_KIND_SINFO, n + k, 80));
        CHECK(!send(ESPIQ_KIND_DATA, 0, 1024));
    }
    uint8_t kind = 0;
    uint32_t last = 0, got = 0;
    while (espiq_fo_waiting()) {
        const uint32_t number = take(&kind);
        CHECK(!got || number > last);
        last = number;
        got++;
    }
    CHECK(!espiq_fo_next());
    CHECK_EQ(last, n + 39); CHECK_EQ(kind, ESPIQ_KIND_SINFO); CHECK_EQ(got, n + 10);
    CHECK_EQ(fill(1024), n);                        /* no memory lost */
}

static void test_fast_first(void)
{
    CHECK(espiq_fo_init(fast, FAST, spill, SPILL, 1024));
    size_t cap;
    bloc_handle_t b[20];
    for (int k = 0; k < 20; k++) {
        b[k] = espiq_fo_alloc(ESPIQ_KIND_DATA, &cap);
        CHECK(b[k] && cap == 1024 && in_fast(b[k]) == (k < 16));
    }
    bloc_release(b[3]);
    b[3] = espiq_fo_alloc(ESPIQ_KIND_DATA, &cap);
    CHECK(in_fast(b[3]));
    /* a buffer still in use must not be cut away under its owner */
    CHECK(!espiq_fo_carve(512));
    for (int k = 0; k < 20; k++) bloc_release(b[k]);
    CHECK(espiq_fo_carve(512));
}

static void test_sizes(void)
{
    CHECK(espiq_fo_init(fast, FAST, spill, SPILL, 2048));
    static const uint16_t sizes[] = {1, 2, 3, 4, 7, 64, 87, 88, 100, 512, 1000, 1024, 1025, 2047, 2048};
    for (uint32_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
        const uint32_t p = sizes[k];
        CHECK(espiq_fo_carve(p));
        const uint32_t n = fill(p);
        const size_t stride = BLOC_BLOCK_STRIDE(ESPIQ_FO_HEADROOM + p + 4);
        CHECK_EQ(n, FAST / stride + SPILL / stride);
        CHECK_EQ(espiq_fo_waiting(), n * (p + 12));
        /* full of DATA: answers and reports still have room */
        CHECK(send(ESPIQ_KIND_RSP, 0, 1024) && send(ESPIQ_KIND_RSP, 1, 1024));
        CHECK(send(ESPIQ_KIND_SINFO, n, 80) && send(ESPIQ_KIND_LOG, n + 1, 6));
        uint8_t kind;
        CHECK_EQ(take(&kind), 0);
        CHECK_EQ(take(&kind), 1);
        for (uint32_t m = 0; m < n + 2; m++) CHECK_EQ(take(&kind), m);
        CHECK_EQ(kind, ESPIQ_KIND_LOG);
        fill(p);                                    /* the next cut has to drop these */
    }
    CHECK(!espiq_fo_carve(0));
    CHECK(!espiq_fo_carve(ESPIQ_FO_MAX_PAYLOAD + 1));
}

/* What is sent back to back must be exactly the frames: the receiver finds each of them, and nothing in between. */
static uint32_t frames, wrong, sent_crc;
static void on_frame(void *ctx, const espiq_frame_t *f)
{
    (void)ctx;
    wrong += f->aux != frames || f->len != 1 + frames * 37 % 1024 || f->payload[f->len - 1] != (frames & 0xff);
    frames++;
}

static void test_complete(void)
{
    CHECK(espiq_fo_init(fast, FAST, spill, SPILL, 1024));
    static uint8_t rx_mem[ESPIQ_HDR_LEN + 1024 + ESPIQ_PCRC_LEN + ESPIQ_HDR_LEN];
    espiq_rx_t rx;
    espiq_rx_init(&rx, rx_mem, sizeof rx_mem, 1024);
    uint32_t bytes = 0, expected = 0;
    for (uint32_t k = 0; k < 500; k++) {
        const uint16_t len = (uint16_t)(1 + k * 37 % 1024);
        const bool pcrc = rnd() & 1;
        size_t cap;
        bloc_handle_t b = espiq_fo_alloc(ESPIQ_KIND_DATA, &cap);
        if (!b) { CHECK(!"no buffer"); return; }
        memset(bloc_data(b), (int)(k & 0xff), len);
        CHECK(espiq_fo_complete(b, ESPIQ_KIND_DATA, 0, k, len, pcrc));
        expected += ESPIQ_HDR_LEN + len + (pcrc ? ESPIQ_PCRC_LEN : 0);
        sent_crc += pcrc;
        espiq_fo_put(ESPIQ_KIND_DATA, b);
        b = espiq_fo_next();
        bytes += bloc_len(b);
        espiq_rx_feed(&rx, bloc_data(b), bloc_len(b), on_frame, NULL);
        bloc_release(b);
    }
    espiq_rx_idle(&rx, on_frame, NULL);
    CHECK_EQ(bytes, expected);
    CHECK_EQ(frames, 500);
    CHECK_EQ(wrong, 0);
    CHECK(sent_crc > 100 && sent_crc < 400);
    size_t cap;
    bloc_handle_t b = espiq_fo_alloc(ESPIQ_KIND_DATA, &cap);
    CHECK(!espiq_fo_complete(b, ESPIQ_KIND_DATA, 0, 0, 1025, false));
    bloc_release(b);
}

static void test_no_spill(void)
{
    CHECK(espiq_fo_init(fast, FAST, NULL, 0, 1024));
    CHECK_EQ(fill(1024), 16);
    espiq_fo_flush();
    CHECK_EQ(espiq_fo_waiting(), 0);
    uint32_t n = 0;
    while (send(ESPIQ_KIND_SINFO, n, 80)) n++;
    CHECK_EQ(n, 10);
    espiq_fo_flush();
}

int main(void)
{
    RUN(test_order);
    RUN(test_reports_when_full);
    RUN(test_fast_first);
    RUN(test_sizes);
    RUN(test_complete);
    RUN(test_no_spill);
    return test_summary();
}
