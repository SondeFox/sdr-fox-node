// SPDX-License-Identifier: MIT OR Apache-2.0
//
// IQ resynthesizer: turns a front end's demodulated level stream back into
// complex baseband so an unmodified SDR client (rtl_tcp, cu8) can run its own
// demodulator and decoders on it.
//
// The front end gives us *when* the discriminator said "above centre" vs
// "below centre". We rebuild a phase-continuous FSK carrier from that:
//
//   f(t) = offset + deviation * shape(level(t) ? +1 : -1)
//   x[n] = A * exp(j * 2*pi * sum f / Fs) + noise
//
// The client sees a clean FSK signal at `offset` from its tuned centre, with
// the same bit timing (to the front end's timestamp resolution) as the air
// signal. Soft information is gone: what the client decodes is exactly the
// front end's hard decisions, so bit errors made by the front end stay. The
// amplitude and noise floor are cosmetic but useful: drive the amplitude
// from RSSI so the client's spectrum and SNR readouts track the real signal.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fox/edges.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FOX_SYNTH_LUT_BITS 10u
#define FOX_SYNTH_LUT_SIZE (1u << FOX_SYNTH_LUT_BITS)
#define FOX_SYNTH_MAX_SHAPE 128u
#define FOX_SYNTH_NOISE_LEN 4096u

typedef struct {
    uint32_t out_rate_hz;  // complex output samples per second
    uint64_t tick_hz;      // clock of the edge timestamps
    int32_t offset_hz;     // carrier position relative to the client's centre
    uint32_t deviation_hz; // +/- deviation of the rebuilt FSK
    uint32_t shape_us;     // moving-average smoothing of the frequency path
    bool invert;           // swap mark/space
    uint8_t amplitude;     // carrier amplitude, LSB (0..120 sensible)
    uint8_t noise_sigma;   // Gaussian noise per component, LSB
    uint32_t seed;
} fox_synth_config_t;

typedef struct {
    uint64_t samples;      // complex samples produced
    uint64_t edges;        // edges consumed
    uint64_t win_high;     // samples with raw level 1 since last window reset
    uint64_t win_total;    // samples since last window reset
} fox_synth_stats_t;

typedef struct {
    fox_synth_config_t cfg;
    uint64_t step_q16;     // ticks per output sample, Q48.16
    uint64_t t_next_q16;   // timestamp of the next output sample, Q48.16
    uint32_t level;        // raw level in force at t_next
    bool have_pending;
    uint32_t pending_level;
    uint64_t pending_t;
    uint32_t phase;
    int32_t off_inc;
    int32_t dev_unit_inc;
    int8_t ma[FOX_SYNTH_MAX_SHAPE];
    uint32_t ma_len;
    uint32_t ma_idx;
    int32_t ma_sum;
    uint32_t rng;
    uint8_t lut_amp;
    uint8_t noise_built;
    int16_t lut[FOX_SYNTH_LUT_SIZE];
    int8_t noise[FOX_SYNTH_NOISE_LEN];
    fox_synth_stats_t st;
} fox_synth_t;

void fox_synth_init(fox_synth_t *s, const fox_synth_config_t *cfg, uint64_t t_start);
// Restart the output clock at `t_start` (after a flush or a long stall).
void fox_synth_restart(fox_synth_t *s, uint64_t t_start);
void fox_synth_set_rate(fox_synth_t *s, uint32_t out_rate_hz, uint64_t t_start);
void fox_synth_set_offset(fox_synth_t *s, int32_t offset_hz);
void fox_synth_set_deviation(fox_synth_t *s, uint32_t deviation_hz);
void fox_synth_set_shape(fox_synth_t *s, uint32_t shape_us);
void fox_synth_set_amplitude(fox_synth_t *s, uint8_t amplitude);
void fox_synth_set_noise(fox_synth_t *s, uint8_t sigma);
void fox_synth_set_invert(fox_synth_t *s, bool invert);

// Produce interleaved cu8 IQ (2 bytes per sample) for every sample time
// before `t_end`, consuming edges from `ring`, writing at most `max_samples`.
// Returns the number of complex samples written.
size_t fox_synth_render(fox_synth_t *s, fox_edge_ring_t *ring, uint64_t t_end,
                        uint8_t *out, size_t max_samples);

// Timestamp (ticks) of the next sample render will produce.
static inline uint64_t fox_synth_next_time(const fox_synth_t *s)
{
    return s->t_next_q16 >> 16;
}

// Fraction of time the raw level was 1 since the last call; resets the window.
// Returns false if fewer than `min_samples` were observed.
bool fox_synth_take_duty(fox_synth_t *s, uint64_t min_samples, float *duty);

#ifdef __cplusplus
}
#endif
