// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Level-edge stream: the common currency between "1-bit" front ends and the
// IQ resynthesizer.
//
// A front end that can only give us the demodulator's decision (SX127x DIO2
// in continuous FSK mode, an OOK slicer, a packet FIFO re-clocked into bits)
// reports each change of that decision as an edge: a timestamp in the front
// end's tick clock plus the new level. The ring is single-producer /
// single-consumer and safe to push from an ISR (all helpers are inline).
//
// Encoding: one uint32_t per edge, `(ticks & ~1) | level`. Ticks are the low
// 32 bits of a free-running counter; the consumer re-extends them to 64 bits
// against its own clock (see fox_edge_extend), so the counter may wrap.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t head;      // producer index (free-running)
    uint32_t tail;      // consumer index (free-running)
    uint32_t mask;      // size - 1, size is a power of two
    uint32_t *buf;
    uint32_t overflows; // edges dropped because the ring was full
} fox_edge_ring_t;

static inline void fox_edge_ring_init(fox_edge_ring_t *r, uint32_t *storage, uint32_t size_pow2)
{
    r->head = 0;
    r->tail = 0;
    r->mask = size_pow2 - 1u;
    r->buf = storage;
    r->overflows = 0;
}

static inline bool fox_edge_push(fox_edge_ring_t *r, uint32_t ticks, uint32_t level)
{
    uint32_t h = r->head;
    uint32_t t = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
    if ((uint32_t)(h - t) > r->mask) {
        r->overflows++;
        return false;
    }
    r->buf[h & r->mask] = (ticks & ~1u) | (level & 1u);
    __atomic_store_n(&r->head, h + 1u, __ATOMIC_RELEASE);
    return true;
}

static inline bool fox_edge_peek(fox_edge_ring_t *r, uint32_t *edge)
{
    uint32_t t = r->tail;
    uint32_t h = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    if (h == t) {
        return false;
    }
    *edge = r->buf[t & r->mask];
    return true;
}

static inline void fox_edge_pop(fox_edge_ring_t *r)
{
    __atomic_store_n(&r->tail, r->tail + 1u, __ATOMIC_RELEASE);
}

static inline uint32_t fox_edge_count(fox_edge_ring_t *r)
{
    return __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) - r->tail;
}

// Drop everything queued (consumer side only).
static inline void fox_edge_flush(fox_edge_ring_t *r)
{
    __atomic_store_n(&r->tail, __atomic_load_n(&r->head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}

static inline uint32_t fox_edge_level(uint32_t edge)
{
    return edge & 1u;
}

// Re-extend a 32-bit edge timestamp to 64 bits relative to `ref` (any 64-bit
// time within +/- 2^31 ticks of the edge).
static inline uint64_t fox_edge_extend(uint32_t edge, uint64_t ref)
{
    int32_t d = (int32_t)((edge & ~1u) - (uint32_t)ref);
    return (uint64_t)((int64_t)ref + d);
}

#ifdef __cplusplus
}
#endif
