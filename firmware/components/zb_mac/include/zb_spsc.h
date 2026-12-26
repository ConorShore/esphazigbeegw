// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_spsc.h - index logic of a lock-free single-producer/single-consumer ring. Complete.
 *
 * Holds indices only; the caller owns the slot array, whose size must be a power of two:
 *
 *     static zb_spsc_t q;  static item_t slot[16];
 *     zb_spsc_init(&q, 16);
 *     producer:  uint32_t i;  if (zb_spsc_can_push(&q, &i)) { slot[i] = x; zb_spsc_push(&q); }
 *     consumer:  uint32_t i;  if (zb_spsc_can_pop(&q, &i))  { use(slot[i]); zb_spsc_pop(&q); }
 *
 * Exactly one thread (or core, or ISR) produces and exactly one consumes. Every call is wait-
 * free. Only zb_spsc_init may not run concurrently with the others. Slots must be in internal
 * RAM if core 1 touches them. Items appear only after push and are reusable only after pop
 * (release/acquire ordering), so no further barriers are needed.
 */
#ifndef ZB_SPSC_H
#define ZB_SPSC_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    _Atomic uint32_t head; /**< Next index to write; free running; written by the producer. */
    _Atomic uint32_t tail; /**< Next index to read; free running; written by the consumer. */
    uint32_t mask;
} zb_spsc_t;

/** @param size number of slots, a power of two, 1..2^31 */
static inline void zb_spsc_init(zb_spsc_t *q, uint32_t size)
{
    atomic_store_explicit(&q->head, 0, memory_order_relaxed);
    atomic_store_explicit(&q->tail, 0, memory_order_relaxed);
    q->mask = size - 1u;
}

/** Items in the ring. Exact for neither side: the other side may be changing it. */
static inline uint32_t zb_spsc_count(zb_spsc_t *q)
{
    const uint32_t t = atomic_load_explicit(&q->tail, memory_order_acquire);
    return atomic_load_explicit(&q->head, memory_order_acquire) - t;
}

/** Producer: true if a slot is free; *slot is its array index. Does not reserve anything. */
static inline bool zb_spsc_can_push(zb_spsc_t *q, uint32_t *slot)
{
    const uint32_t h = atomic_load_explicit(&q->head, memory_order_relaxed);
    *slot = h & q->mask;
    return h - atomic_load_explicit(&q->tail, memory_order_acquire) <= q->mask;
}

/** Producer: publish the slot returned by zb_spsc_can_push. */
static inline void zb_spsc_push(zb_spsc_t *q)
{
    const uint32_t h = atomic_load_explicit(&q->head, memory_order_relaxed);
    atomic_store_explicit(&q->head, h + 1u, memory_order_release);
}

/** Consumer: true if an item is present; *slot is its array index. Peeks, does not remove. */
static inline bool zb_spsc_can_pop(zb_spsc_t *q, uint32_t *slot)
{
    const uint32_t t = atomic_load_explicit(&q->tail, memory_order_relaxed);
    *slot = t & q->mask;
    return atomic_load_explicit(&q->head, memory_order_acquire) != t;
}

/** Consumer: release the slot returned by zb_spsc_can_pop. */
static inline void zb_spsc_pop(zb_spsc_t *q)
{
    const uint32_t t = atomic_load_explicit(&q->tail, memory_order_relaxed);
    atomic_store_explicit(&q->tail, t + 1u, memory_order_release);
}

#endif /* ZB_SPSC_H */
