/* SPDX-License-Identifier: GPL-3.0-or-later (with the linking exception in LICENSE-EXCEPTION.md)
 *
 * A ring of pointers between two contexts, usually two cores: one puts, the other takes, nobody waits and nobody locks.
 * What the producer wrote before put() is visible to the consumer after take(), so a pointer hands over all it points
 * to. The slots belong to the caller; their number is a power of two and all of them can be used.
 */
#ifndef ESPIQ_SPSC_H
#define ESPIQ_SPSC_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    void **slot;
    uint32_t mask;                 /* number of slots - 1 */
    _Atomic uint32_t head, tail;   /* free running: slots filled so far, slots emptied so far */
} espiq_spsc_t;

/* Empties the ring. Only while neither side uses it. */
static inline void espiq_spsc_init(espiq_spsc_t *r, void **slot, uint32_t n)
{
    r->slot = slot;
    r->mask = n - 1u;
    atomic_store_explicit(&r->tail, 0u, memory_order_relaxed);
    atomic_store_explicit(&r->head, 0u, memory_order_release);
}

/* Producer. false: full. */
static inline __attribute__((always_inline)) bool espiq_spsc_put(espiq_spsc_t *r, void *p)
{
    const uint32_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    if (head - atomic_load_explicit(&r->tail, memory_order_acquire) > r->mask) return false;
    r->slot[head & r->mask] = p;
    atomic_store_explicit(&r->head, head + 1u, memory_order_release);
    return true;
}

/* Consumer. NULL: empty. */
static inline __attribute__((always_inline)) void *espiq_spsc_take(espiq_spsc_t *r)
{
    const uint32_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    if (atomic_load_explicit(&r->head, memory_order_acquire) == tail) return NULL;
    void *p = r->slot[tail & r->mask];
    atomic_store_explicit(&r->tail, tail + 1u, memory_order_release);
    return p;
}

/* Either side: slots in use, as seen a moment ago. */
static inline uint32_t espiq_spsc_used(espiq_spsc_t *r)
{
    const uint32_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
    return atomic_load_explicit(&r->head, memory_order_acquire) - tail;
}

#endif
