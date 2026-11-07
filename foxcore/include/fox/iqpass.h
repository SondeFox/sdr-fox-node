// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Native-IQ path without resampling, for small single-core targets (the
// nRF52840 in the Seeed MeshTracker X1). When the client asks for the front
// end's own rate, the only work left is what fox/iqconv.h does besides
// resampling:
//
//  * remove DC (the LR2021 ROM path has no DC correction),
//  * scale int16 into cu8 with a digital gain that can follow the noise
//    (same law and defaults as fox_iqconv_set_auto: output RMS toward a
//    target, immediate back-off when samples clip).
//
// One pass in fixed point: the DC estimate moves once per block (same time
// constant as a per-sample IIR at dc_alpha), the gain is Q12 and clipping
// saturates; the gain law runs in float every 1024 samples.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float dc_i, dc_q;    // running DC estimate (input units)
    float dc_alpha;      // 0 disables DC removal
    float scale;         // input units -> LSB
    float auto_rms;      // > 0: automatic gain toward this output RMS (LSB)
    float auto_tau_samples;
    float scale_min, scale_max;
    float pow_acc;
    uint32_t pow_n;
    uint32_t clip_window;
    uint64_t count, clipped;
} fox_iqpass_t;

void fox_iqpass_init(fox_iqpass_t *c, float scale, float dc_alpha);
// Enable (target_rms > 0) or disable automatic digital gain.
void fox_iqpass_set_auto(fox_iqpass_t *c, float target_rms, float tau_samples, float scale_min,
                         float scale_max);
// Convert `n` interleaved int16 pairs into `n` cu8 pairs.
void fox_iqpass_cs16(fox_iqpass_t *c, const int16_t *in, size_t n, uint8_t *out);

#ifdef __cplusplus
}
#endif
