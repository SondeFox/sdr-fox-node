// SPDX-License-Identifier: MIT OR Apache-2.0
#include "fox/synth.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#if defined(ESP_PLATFORM)
#include "esp_attr.h"
#define FOX_HOT IRAM_ATTR
#else
#define FOX_HOT
#endif

static uint32_t xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

// Unit sine in Q14, built once. Rescaling it per amplitude change is ~1k
// multiplies (microseconds on an ESP32) instead of ~1k sinf calls.
static int16_t s_sin_q14[FOX_SYNTH_LUT_SIZE];
static bool s_sin_ready;

static void build_lut(fox_synth_t *s)
{
    if (!s_sin_ready) {
        for (uint32_t i = 0; i < FOX_SYNTH_LUT_SIZE; ++i) {
            s_sin_q14[i] = (int16_t)lrintf(16384.f * sinf((float)(2.0 * M_PI) * (float)i /
                                                          (float)FOX_SYNTH_LUT_SIZE));
        }
        s_sin_ready = true;
    }
    const int32_t a = s->cfg.amplitude;
    for (uint32_t i = 0; i < FOX_SYNTH_LUT_SIZE; ++i) {
        s->lut[i] = (int16_t)((a * s_sin_q14[i] + 8192) >> 14);
    }
    s->lut_amp = s->cfg.amplitude;
}

static void build_noise(fox_synth_t *s)
{
    const float sigma = (float)s->cfg.noise_sigma;
    uint32_t r = s->cfg.seed ? s->cfg.seed : 0x9e3779b9u;
    for (uint32_t i = 0; i < FOX_SYNTH_NOISE_LEN; i += 2) {
        // Box-Muller; u1 in (0,1].
        float u1 = ((float)(xorshift32(&r) >> 8) + 1.0f) * (1.0f / 16777216.0f);
        float u2 = (float)(xorshift32(&r) >> 8) * (1.0f / 16777216.0f);
        float mag = sigma * sqrtf(-2.0f * logf(u1));
        float a = mag * cosf((float)(2.0 * M_PI) * u2);
        float b = mag * sinf((float)(2.0 * M_PI) * u2);
        a = a > 127.f ? 127.f : (a < -127.f ? -127.f : a);
        b = b > 127.f ? 127.f : (b < -127.f ? -127.f : b);
        s->noise[i] = (int8_t)lrintf(a);
        s->noise[i + 1] = (int8_t)lrintf(b);
    }
    s->noise_built = s->cfg.noise_sigma;
}

static void derive(fox_synth_t *s)
{
    const uint32_t rate = s->cfg.out_rate_hz ? s->cfg.out_rate_hz : 1u;
    s->step_q16 = (s->cfg.tick_hz << 16) / rate;

    uint64_t len = ((uint64_t)s->cfg.shape_us * rate + 500000u) / 1000000u;
    if (len < 1) {
        len = 1;
    }
    if (len > FOX_SYNTH_MAX_SHAPE) {
        len = FOX_SYNTH_MAX_SHAPE;
    }
    s->ma_len = (uint32_t)len;
    s->ma_idx = 0;
    // Pre-fill the shaping window with the current level so a restart does
    // not inject a frequency transient.
    int8_t v = (s->level ^ (s->cfg.invert ? 1u : 0u)) ? 1 : -1;
    for (uint32_t i = 0; i < s->ma_len; ++i) {
        s->ma[i] = v;
    }
    s->ma_sum = (int32_t)v * (int32_t)s->ma_len;

    s->off_inc = (int32_t)(((int64_t)s->cfg.offset_hz * 4294967296LL) / (int64_t)rate);
    int64_t dev_inc = ((int64_t)s->cfg.deviation_hz * 4294967296LL) / (int64_t)rate;
    s->dev_unit_inc = (int32_t)(dev_inc / (int64_t)s->ma_len);
}

void fox_synth_init(fox_synth_t *s, const fox_synth_config_t *cfg, uint64_t t_start)
{
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    s->rng = cfg->seed ? cfg->seed : 0x2545f491u;
    build_lut(s);
    build_noise(s);
    derive(s);
    s->t_next_q16 = t_start << 16;
}

void fox_synth_restart(fox_synth_t *s, uint64_t t_start)
{
    s->t_next_q16 = t_start << 16;
    s->have_pending = false;
}

void fox_synth_set_rate(fox_synth_t *s, uint32_t out_rate_hz, uint64_t t_start)
{
    s->cfg.out_rate_hz = out_rate_hz;
    derive(s);
    fox_synth_restart(s, t_start);
}

void fox_synth_set_offset(fox_synth_t *s, int32_t offset_hz)
{
    if (offset_hz != s->cfg.offset_hz) {
        s->cfg.offset_hz = offset_hz;
        s->off_inc = (int32_t)(((int64_t)offset_hz * 4294967296LL) / (int64_t)s->cfg.out_rate_hz);
    }
}

void fox_synth_set_deviation(fox_synth_t *s, uint32_t deviation_hz)
{
    if (deviation_hz != s->cfg.deviation_hz) {
        s->cfg.deviation_hz = deviation_hz;
        derive(s);
    }
}

void fox_synth_set_shape(fox_synth_t *s, uint32_t shape_us)
{
    if (shape_us != s->cfg.shape_us) {
        s->cfg.shape_us = shape_us;
        derive(s);
    }
}

void fox_synth_set_amplitude(fox_synth_t *s, uint8_t amplitude)
{
    if (amplitude > 127) {
        amplitude = 127;
    }
    if (amplitude != s->lut_amp) {
        s->cfg.amplitude = amplitude;
        build_lut(s);
    }
}

void fox_synth_set_noise(fox_synth_t *s, uint8_t sigma)
{
    if (sigma != s->noise_built) {
        s->cfg.noise_sigma = sigma;
        build_noise(s);
    }
}

void fox_synth_set_invert(fox_synth_t *s, bool invert)
{
    if (invert != s->cfg.invert) {
        s->cfg.invert = invert;
        derive(s);
    }
}

static inline uint8_t clamp_u8(int32_t v)
{
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

FOX_HOT size_t fox_synth_render(fox_synth_t *s, fox_edge_ring_t *ring, uint64_t t_end,
                                uint8_t *out, size_t max_samples)
{
    const uint64_t tend_q16 = t_end << 16;
    const uint64_t step = s->step_q16;
    const uint32_t inv = s->cfg.invert ? 1u : 0u;
    const uint32_t ma_len = s->ma_len;
    const int32_t off_inc = s->off_inc;
    const int32_t dev_unit = s->dev_unit_inc;
    const int16_t *lut = s->lut;
    const int8_t *noise = s->noise;

    uint64_t tn = s->t_next_q16;
    uint32_t level = s->level;
    uint32_t phase = s->phase;
    uint32_t ma_idx = s->ma_idx;
    int32_t ma_sum = s->ma_sum;
    uint32_t rng = s->rng;
    uint64_t high = 0;
    uint64_t edges = 0;
    size_t n = 0;

    while (n < max_samples && tn < tend_q16) {
        const uint64_t ts = tn >> 16;
        for (;;) {
            if (!s->have_pending) {
                uint32_t e;
                if (!fox_edge_peek(ring, &e)) {
                    break;
                }
                fox_edge_pop(ring);
                s->pending_t = fox_edge_extend(e, t_end);
                s->pending_level = fox_edge_level(e);
                s->have_pending = true;
            }
            if (s->pending_t <= ts) {
                level = s->pending_level;
                s->have_pending = false;
                ++edges;
            } else {
                break;
            }
        }
        high += level;

        const int8_t sym = (level ^ inv) ? 1 : -1;
        ma_sum += sym - s->ma[ma_idx];
        s->ma[ma_idx] = sym;
        if (++ma_idx == ma_len) {
            ma_idx = 0;
        }

        phase += (uint32_t)off_inc + (uint32_t)(dev_unit * ma_sum);
        const uint32_t li = phase >> (32u - FOX_SYNTH_LUT_BITS);
        const int32_t si = lut[li];
        const int32_t ci = lut[(li + FOX_SYNTH_LUT_SIZE / 4u) & (FOX_SYNTH_LUT_SIZE - 1u)];

        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        out[2 * n] = clamp_u8(128 + ci + noise[rng & (FOX_SYNTH_NOISE_LEN - 1u)]);
        out[2 * n + 1] = clamp_u8(128 + si + noise[(rng >> 12) & (FOX_SYNTH_NOISE_LEN - 1u)]);

        tn += step;
        ++n;
    }

    s->t_next_q16 = tn;
    s->level = level;
    s->phase = phase;
    s->ma_idx = ma_idx;
    s->ma_sum = ma_sum;
    s->rng = rng;
    s->st.samples += n;
    s->st.edges += edges;
    s->st.win_high += high;
    s->st.win_total += n;
    return n;
}

bool fox_synth_take_duty(fox_synth_t *s, uint64_t min_samples, float *duty)
{
    if (s->st.win_total < min_samples || s->st.win_total == 0) {
        return false;
    }
    *duty = (float)((double)s->st.win_high / (double)s->st.win_total);
    s->st.win_high = 0;
    s->st.win_total = 0;
    return true;
}
