// SPDX-License-Identifier: MIT OR Apache-2.0
#include "fox/bits.h"

void fox_bitclock_init(fox_bitclock_t *bc, uint64_t tick_hz, uint32_t bit_rate, uint64_t t_start)
{
    bc->ticks_per_bit_q16 = (tick_hz << 16) / (bit_rate ? bit_rate : 1u);
    bc->level = 0;
    bc->primed = false;
    fox_bitclock_anchor(bc, t_start);
}

void fox_bitclock_anchor(fox_bitclock_t *bc, uint64_t t_start)
{
    bc->t_q16 = t_start << 16;
}

size_t fox_bitclock_push(fox_bitclock_t *bc, fox_edge_ring_t *ring, const uint8_t *bytes,
                         size_t nbits, bool msb_first)
{
    size_t pushed = 0;
    for (size_t i = 0; i < nbits; ++i) {
        const uint8_t byte = bytes[i >> 3];
        const unsigned bit = msb_first ? (7u - (unsigned)(i & 7u)) : (unsigned)(i & 7u);
        const uint32_t level = (byte >> bit) & 1u;
        if (!bc->primed || level != bc->level) {
            if (!fox_edge_push(ring, (uint32_t)(bc->t_q16 >> 16), level)) {
                return 0;
            }
            bc->level = level;
            bc->primed = true;
            ++pushed;
        }
        bc->t_q16 += bc->ticks_per_bit_q16;
    }
    return pushed;
}
