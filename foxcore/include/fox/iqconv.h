// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Native-IQ path: front ends that hand us real complex samples (LR2021 raw
// CS16 route, ESP32 Wi-Fi baseband capture, ...) go through this instead of
// the resynthesizer. It does what an rtl_tcp client expects the dongle to do:
//
//  * resample from the front end's *measured* rate to the exact rate the
//    client asked for (the LR2021 raw route runs ~0.5% off nominal, and an
//    rtl_tcp client has no way to learn the true rate),
//  * remove DC (the LR2021 ROM path has no DC correction),
//  * optionally shift the spectrum (a front end tuned off the client's
//    centre, see frontend_t.lo_offset_hz),
//  * scale int16 into the cu8 range with a programmable digital gain.
//
// Resampling is linear interpolation: fine for the small ratio corrections
// and modest up-sampling this path needs. Large decimations (e.g. a 20 MS/s
// Wi-Fi capture down to 250 kS/s) need a proper CIC/FIR stage in front.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t step_q32;   // input samples per output sample, Q32.32
    uint64_t frac_q32;   // position of the next output between prev and cur
    float prev_i, prev_q;
    float cur_i, cur_q;  // sample whose interval was cut short by a full output
    bool have_cur;
    bool primed;
    float dc_i, dc_q;    // running DC estimate (input units)
    float dc_alpha;      // 0 disables DC removal
    // Frequency shift (fox_iqconv_set_shift): a unit phasor that turns by
    // (rot_di, rot_dq) per input sample, renormalized every 4096 samples.
    float shift_hz;      // 0: off
    float rot_i, rot_q, rot_di, rot_dq;
    uint32_t rot_n;
    double in_rate_hz;
    float scale;         // input units -> LSB
    // Automatic digital gain: when auto_rms > 0, `scale` follows the output
    // RMS toward auto_rms LSB (time constant ~auto_tau_samples), backing off
    // fast when samples clip. Bounds: [scale_min, scale_max].
    float auto_rms;
    float auto_tau_samples;
    float scale_min, scale_max;
    float pow_acc;       // single precision: no double FPU on ESP32-class targets
    uint32_t pow_n;
    uint32_t clip_window;
    uint64_t in_count, out_count, clipped;
} fox_iqconv_t;

void fox_iqconv_init(fox_iqconv_t *c, double in_rate_hz, double out_rate_hz, float scale,
                     float dc_alpha);
void fox_iqconv_set_rates(fox_iqconv_t *c, double in_rate_hz, double out_rate_hz);
// Enable (target_rms > 0) or disable automatic digital gain.
void fox_iqconv_set_auto(fox_iqconv_t *c, float target_rms, float tau_samples, float scale_min,
                         float scale_max);
// Move every input frequency by `shift_hz` (positive: up), after DC removal
// and before resampling, so the source's DC moves away with the spectrum
// already removed. 0 turns it off. Follows later fox_iqconv_set_rates().
void fox_iqconv_set_shift(fox_iqconv_t *c, float shift_hz);
// Convert up to `n_in` interleaved int16 pairs into at most `max_out` cu8
// pairs. Returns pairs written; `*consumed` (if non-NULL) receives how many
// input pairs were absorbed. When `out` fills first, feed the remaining input
// (from `in + 2 * *consumed`) on the next call; the stream stays continuous.
size_t fox_iqconv_cs16(fox_iqconv_t *c, const int16_t *in, size_t n_in, uint8_t *out,
                       size_t max_out, size_t *consumed);

#ifdef __cplusplus
}
#endif
