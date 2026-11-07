// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Host-side model of an SX127x in continuous FSK mode with the bit
// synchronizer off: LO mix -> channel filter (RxBw, single-sided) -> FM
// discriminator -> zero-threshold slicer -> DIO2 edges. Timestamps are
// interpolated to the zero crossing and can be dithered to model GPIO ISR
// latency. Used to validate the resynthesis path offline against recordings
// and to drive the host rtl_tcp simulator.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fox/edges.h"

typedef struct {
    double in_rate_hz;   // input IQ rate
    double lo_hz;        // LO relative to the input's centre
    double rxbw_ssb_hz;  // SX127x RxBw (single side)
    uint64_t tick_hz;    // timestamp clock
    double jitter_us;    // uniform +/- ISR jitter
    double rssi_ref_dbm; // dBm reported for a full-scale input tone
} sx_emul_config_t;

typedef struct {
    sx_emul_config_t cfg;
    float *taps;
    int ntaps;
    float *hist_i;
    float *hist_q;
    int hpos;
    double nco_phase;
    double nco_inc;
    float prev_i, prev_q;
    float prev_d;
    uint32_t level;
    bool primed;
    uint64_t n;          // input samples consumed
    double pow_acc;
    uint32_t pow_n;
    float rssi_dbm;
    uint32_t rng;
} sx_emul_t;

int sx_emul_init(sx_emul_t *e, const sx_emul_config_t *cfg);
void sx_emul_free(sx_emul_t *e);
void sx_emul_set_lo(sx_emul_t *e, double lo_hz);
// Process `n` complex float samples; pushes edges into `ring`. Returns false if
// the ring overflowed.
bool sx_emul_process(sx_emul_t *e, const float *iq, size_t n, fox_edge_ring_t *ring);
// Timestamp (ticks) of the next input sample.
uint64_t sx_emul_now(const sx_emul_t *e);
// RSSI over the last ~1 ms of input, in emulated dBm.
float sx_emul_rssi(const sx_emul_t *e);
