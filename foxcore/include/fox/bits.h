// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Bit-synchronous front ends (packet FIFOs: LR20xx, SX126x, SX127x packet
// mode) deliver decided bits at a known bit rate instead of edges. These
// helpers re-clock such bits into the edge stream so the same resynthesizer
// serves both kinds of hardware.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fox/edges.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t t_q16;          // timestamp of the next bit boundary, ticks Q48.16
    uint64_t ticks_per_bit_q16;
    uint32_t level;          // last level pushed
    bool primed;
} fox_bitclock_t;

void fox_bitclock_init(fox_bitclock_t *bc, uint64_t tick_hz, uint32_t bit_rate, uint64_t t_start);
// Re-anchor the clock (e.g. at a packet's sync-word timestamp).
void fox_bitclock_anchor(fox_bitclock_t *bc, uint64_t t_start);
// Push `nbits` bits from `bytes` (MSB first when msb_first) as edges. Returns
// the number of edges pushed (0 if the ring overflowed part-way).
size_t fox_bitclock_push(fox_bitclock_t *bc, fox_edge_ring_t *ring, const uint8_t *bytes,
                         size_t nbits, bool msb_first);

#ifdef __cplusplus
}
#endif
