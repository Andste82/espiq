/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 * espiq/spsc.h: order, limits, wrap of the counters, and two threads that pass blocks round. */
#include <pthread.h>
#include <sched.h>

#include "espiq/spsc.h"
#include "test.h"

#define ROUNDS 400000u
#define BLOCKS 8u

typedef struct { uint32_t number, copy; } block_t;
static void *to_slots[4], *back_slots[8];
static espiq_spsc_t to, back;

static void test_limits(void)
{
    void *slots[4];
    int v[5];
    espiq_spsc_t r;
    espiq_spsc_init(&r, slots, 4);
    atomic_store(&r.head, 0xfffffffeu);          /* the counters wrap on the way */
    atomic_store(&r.tail, 0xfffffffeu);
    CHECK(!espiq_spsc_take(&r));
    for (int k = 0; k < 4; k++) CHECK(espiq_spsc_put(&r, &v[k]));
    CHECK(!espiq_spsc_put(&r, &v[4]));
    CHECK_EQ(espiq_spsc_used(&r), 4);
    for (int k = 0; k < 4; k++) CHECK(espiq_spsc_take(&r) == &v[k]);
    CHECK(!espiq_spsc_take(&r));
    CHECK_EQ(espiq_spsc_used(&r), 0);
}

static void *producer(void *arg)
{
    (void)arg;
    for (uint32_t n = 0; n < ROUNDS;) {
        block_t *b = espiq_spsc_take(&back);
        if (!b) { sched_yield(); continue; }
        b->number = n;
        b->copy = ~n;
        while (!espiq_spsc_put(&to, b)) sched_yield();
        n++;
    }
    return NULL;
}

static void test_threads(void)
{
    static block_t blocks[BLOCKS];
    espiq_spsc_init(&to, to_slots, 4);
    espiq_spsc_init(&back, back_slots, 8);
    for (uint32_t k = 0; k < BLOCKS; k++) CHECK(espiq_spsc_put(&back, &blocks[k]));
    pthread_t t;
    CHECK_EQ(pthread_create(&t, NULL, producer, NULL), 0);
    uint32_t bad = 0;
    for (uint32_t n = 0; n < ROUNDS;) {
        block_t *b = espiq_spsc_take(&to);
        if (!b) { sched_yield(); continue; }
        bad += b->number != n || b->copy != ~n;
        while (!espiq_spsc_put(&back, b)) sched_yield();
        n++;
    }
    pthread_join(t, NULL);
    CHECK_EQ(bad, 0);
    CHECK_EQ(espiq_spsc_used(&back), BLOCKS);
}

int main(void)
{
    RUN(test_limits);
    RUN(test_threads);
    return test_summary();
}
