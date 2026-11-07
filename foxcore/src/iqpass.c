// SPDX-License-Identifier: MIT OR Apache-2.0
#include "fox/iqpass.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

void fox_iqpass_init(fox_iqpass_t *c, float scale, float dc_alpha)
{
    c->dc_i = c->dc_q = 0.f;
    c->dc_alpha = dc_alpha;
    c->scale = scale;
    c->auto_rms = 0.f;
    c->auto_tau_samples = 1.f;
    c->scale_min = c->scale_max = scale;
    c->pow_acc = 0.f;
    c->pow_n = 0;
    c->clip_window = 0;
    c->count = c->clipped = 0;
}

void fox_iqpass_set_auto(fox_iqpass_t *c, float target_rms, float tau_samples, float scale_min,
                         float scale_max)
{
    c->auto_rms = target_rms;
    c->auto_tau_samples = tau_samples > 1.f ? tau_samples : 1.f;
    c->scale_min = scale_min;
    c->scale_max = scale_max;
    c->pow_acc = 0.f;
    c->pow_n = 0;
    c->clip_window = 0;
}

// The fox_iqconv auto-gain law, run every 1024 output samples.
static void auto_gain(fox_iqpass_t *c)
{
    const float rms = sqrtf(c->pow_acc / (float)c->pow_n);
    float ratio = rms > 0.01f ? c->auto_rms / rms : 4.f;
    if (c->clip_window > c->pow_n / 1000u) {
        ratio = 0.7f;
    }
    const float k = (float)c->pow_n / c->auto_tau_samples;
    float step = powf(ratio, k > 1.f ? 1.f : k);
    if (ratio < 1.f && c->clip_window) {
        step = ratio;
    }
    float s = c->scale * step;
    if (s < c->scale_min) s = c->scale_min;
    if (s > c->scale_max) s = c->scale_max;
    c->scale = s;
    c->pow_acc = 0.f;
    c->pow_n = 0;
    c->clip_window = 0;
}

// Fixed point for the inner loop, cheap enough for a 64 MHz Cortex-M4:
//  * DC: the estimate moves once per block (up to 1024 pairs) by the block
//    mean, with the same time constant as a per-sample IIR of rate dc_alpha;
//    each sample only subtracts it.
//  * gain: Q12 on samples saturated to int16, so the product fits 32 bits.
//  * clipping: a saturating instruction where the target has one.
#if defined(__ARM_FEATURE_SAT) && __ARM_FEATURE_SAT
#include <arm_acle.h>
#define SAT8(v) __ssat((v), 8)
#else
static inline int32_t SAT8(int32_t v) { return v > 127 ? 127 : v < -128 ? -128 : v; }
#endif

static inline int32_t sat16(int32_t v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : v;
}

void fox_iqpass_cs16(fox_iqpass_t *c, const int16_t *in, size_t n, uint8_t *out)
{
    const bool dc_on = c->dc_alpha > 0.f;
    size_t j = 0;
    while (j < n) {
        size_t end = n;
        const size_t limit = c->auto_rms > 0.f ? 1024u - c->pow_n : 1024u;
        if (n - j > limit) {
            end = j + limit;
        }
        int32_t s = (int32_t)(c->scale * 4096.f + 0.5f); // <= 8.0 -> 32768
        if (s > 32767) s = 32767;                        // fits a signed halfword
        const int32_t di = dc_on ? (int32_t)lrintf(c->dc_i) : 0;
        const int32_t dq = dc_on ? (int32_t)lrintf(c->dc_q) : 0;
        int32_t sum_i = 0, sum_q = 0;
        uint32_t acc = 0, clips = 0;
        const size_t j0 = j;
#if defined(__ARM_FEATURE_SIMD32) && __ARM_FEATURE_SIMD32 && defined(__ARM_FEATURE_SAT) && __ARM_FEATURE_SAT
        // Cortex-M4 DSP path: one 32-bit load per pair (I in the low half),
        // saturating packed DC subtraction, halfword multiplies, dual MAC.
        const uint32_t dcp = ((uint32_t)(uint16_t)dq << 16) | (uint16_t)di;
        const int16_t *p = in + 2 * j;
        uint8_t *o = out + 2 * j;
        for (; j < end; ++j, p += 2, o += 2) {
            uint32_t w;
            memcpy(&w, p, 4);
            sum_i += (int16_t)w;
            sum_q += (int32_t)w >> 16;
            const uint32_t d = (uint32_t)__qsub16((int16x2_t)w, (int16x2_t)dcp);
            const int32_t vi = __smlabb((int32_t)d, s, 2048) >> 12;
            const int32_t vq = __smlatb((int32_t)d, s, 2048) >> 12;
            const int32_t oi = __ssat(vi, 8), oq = __ssat(vq, 8);
            clips += (uint32_t)(oi != vi) + (uint32_t)(oq != vq);
            const uint32_t pk = ((uint32_t)oq << 16) | ((uint32_t)oi & 0xFFFFu);
            acc = (uint32_t)__smlad((int16x2_t)pk, (int16x2_t)pk, (int32_t)acc);
            const uint16_t ob = (uint16_t)((uint8_t)(oi + 128) | ((uint16_t)(uint8_t)(oq + 128) << 8));
            memcpy(o, &ob, 2);
        }
#else
        for (; j < end; ++j) {
            const int32_t xi = in[2 * j], xq = in[2 * j + 1];
            sum_i += xi;
            sum_q += xq;
            const int32_t vi = (sat16(xi - di) * s + 2048) >> 12;
            const int32_t vq = (sat16(xq - dq) * s + 2048) >> 12;
            const int32_t oi = SAT8(vi), oq = SAT8(vq);
            clips += (uint32_t)(oi != vi) + (uint32_t)(oq != vq);
            acc += (uint32_t)(oi * oi + oq * oq);
            out[2 * j] = (uint8_t)(oi + 128);
            out[2 * j + 1] = (uint8_t)(oq + 128);
        }
#endif
        const size_t m = end - j0;
        if (dc_on && m) {
            // Per-sample IIR over m samples: dc += (1 - (1 - a)^m) * (mean - dc).
            const float k = 1.f - powf(1.f - c->dc_alpha, (float)m);
            c->dc_i += k * ((float)sum_i / (float)m - c->dc_i);
            c->dc_q += k * ((float)sum_q / (float)m - c->dc_q);
        }
        c->clipped += clips;
        if (c->auto_rms > 0.f) {
            c->pow_acc += (float)acc;
            c->clip_window += clips;
            c->pow_n += (uint32_t)m;
            if (c->pow_n >= 1024u) {
                auto_gain(c);
            }
        }
    }
    c->count += n;
}
