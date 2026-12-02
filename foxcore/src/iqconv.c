// SPDX-License-Identifier: MIT OR Apache-2.0
#include "fox/iqconv.h"

#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#if defined(ESP_PLATFORM)
#include "esp_attr.h"
#define FOX_HOT IRAM_ATTR
#else
#define FOX_HOT
#endif

void fox_iqconv_init(fox_iqconv_t *c, double in_rate_hz, double out_rate_hz, float scale,
                     float dc_alpha)
{
    c->frac_q32 = 0;
    c->prev_i = c->prev_q = 0;
    c->primed = false;
    c->have_cur = false;
    c->dc_i = c->dc_q = 0;
    c->dc_alpha = dc_alpha;
    c->shift_hz = 0.f;
    c->rot_i = 1.f;
    c->rot_q = 0.f;
    c->rot_di = 1.f;
    c->rot_dq = 0.f;
    c->rot_n = 0;
    c->scale = scale;
    c->in_count = c->out_count = c->clipped = 0;
    c->auto_rms = 0.f;
    c->auto_tau_samples = 0.f;
    c->scale_min = c->scale_max = scale;
    c->pow_acc = 0;
    c->pow_n = 0;
    c->clip_window = 0;
    fox_iqconv_set_rates(c, in_rate_hz, out_rate_hz);
}

void fox_iqconv_set_auto(fox_iqconv_t *c, float target_rms, float tau_samples, float scale_min,
                         float scale_max)
{
    c->auto_rms = target_rms;
    c->auto_tau_samples = tau_samples > 1.f ? tau_samples : 1.f;
    c->scale_min = scale_min;
    c->scale_max = scale_max;
    c->pow_acc = 0;
    c->pow_n = 0;
    c->clip_window = 0;
}

// Update the automatic gain every 1024 output samples.
static void auto_gain(fox_iqconv_t *c)
{
    const float rms = sqrtf(c->pow_acc / (float)c->pow_n); // output LSB
    float target = c->auto_rms;
    float ratio = rms > 0.01f ? target / rms : 4.f;
    // Clipping outranks the RMS target: back off quickly.
    if (c->clip_window > c->pow_n / 1000u) {
        ratio = 0.7f;
    }
    // First-order step toward the target in the log domain.
    const float k = (float)c->pow_n / c->auto_tau_samples;
    float step = powf(ratio, k > 1.f ? 1.f : k);
    if (ratio < 1.f && c->clip_window) {
        step = ratio; // immediate on clipping
    }
    float s = c->scale * step;
    if (s < c->scale_min) s = c->scale_min;
    if (s > c->scale_max) s = c->scale_max;
    c->scale = s;
    c->pow_acc = 0;
    c->pow_n = 0;
    c->clip_window = 0;
}

// Per-input-sample rotation for the current shift and input rate. The phasor
// itself keeps turning from where it was: no phase step in the output.
static void shift_step(fox_iqconv_t *c)
{
    if (c->shift_hz == 0.f || !(c->in_rate_hz > 0)) {
        c->rot_di = 1.f;
        c->rot_dq = 0.f;
        return;
    }
    const double w = 2.0 * M_PI * (double)c->shift_hz / c->in_rate_hz;
    c->rot_di = (float)cos(w);
    c->rot_dq = (float)sin(w);
}

void fox_iqconv_set_rates(fox_iqconv_t *c, double in_rate_hz, double out_rate_hz)
{
    c->step_q32 = (uint64_t)llround(in_rate_hz / out_rate_hz * 4294967296.0);
    c->in_rate_hz = in_rate_hz;
    shift_step(c);
}

void fox_iqconv_set_shift(fox_iqconv_t *c, float shift_hz)
{
    c->shift_hz = shift_hz;
    if (shift_hz == 0.f) {
        c->rot_i = 1.f;
        c->rot_q = 0.f;
    }
    shift_step(c);
}

static inline uint8_t to_u8(float v, uint64_t *clipped)
{
    // Round half up without lrintf (a libcall on some targets).
    const float f = v + 128.5f;
    long r = (long)f;
    if (f < 0.f) {
        r = -1; // (long) truncates toward zero; anything below 0 clips anyway
    }
    if (r < 0) {
        ++*clipped;
        return 0;
    }
    if (r > 255) {
        ++*clipped;
        return 255;
    }
    return (uint8_t)r;
}

FOX_HOT size_t fox_iqconv_cs16(fox_iqconv_t *c, const int16_t *in, size_t n_in, uint8_t *out,
                       size_t max_out, size_t *consumed)
{
    size_t n_out = 0;
    size_t k = 0;
    const uint64_t one = 1ull << 32;
    for (; k < n_in; ++k) {
        float xi, xq;
        if (c->have_cur) {
            // Resuming the sample the previous call could not finish; the
            // caller re-feeds it as in[0], already DC-corrected here.
            xi = c->cur_i;
            xq = c->cur_q;
        } else {
            xi = (float)in[2 * k];
            xq = (float)in[2 * k + 1];
            if (c->dc_alpha > 0.f) {
                c->dc_i += c->dc_alpha * (xi - c->dc_i);
                c->dc_q += c->dc_alpha * (xq - c->dc_q);
                xi -= c->dc_i;
                xq -= c->dc_q;
            }
            if (c->shift_hz != 0.f) {
                const float ri = c->rot_i, rq = c->rot_q;
                const float ti = xi * ri - xq * rq;
                xq = xi * rq + xq * ri;
                xi = ti;
                float ni = ri * c->rot_di - rq * c->rot_dq;
                float nq = ri * c->rot_dq + rq * c->rot_di;
                if (++c->rot_n >= 4096u) {
                    // Float rounding would let |phasor| drift; pull it back.
                    const float g = 1.f / sqrtf(ni * ni + nq * nq);
                    ni *= g;
                    nq *= g;
                    c->rot_n = 0;
                }
                c->rot_i = ni;
                c->rot_q = nq;
            }
            if (!c->primed) {
                c->prev_i = xi;
                c->prev_q = xq;
                c->primed = true;
                continue;
            }
        }
        // Emit every output instant that falls in [prev, cur).
        while (c->frac_q32 < one) {
            if (n_out == max_out) {
                c->cur_i = xi;
                c->cur_q = xq;
                c->have_cur = true;
                goto done;
            }
            // Top 24 bits of the 32-bit fraction -> [0, 1) in float.
            const float t = (float)(uint32_t)(c->frac_q32 >> 8) * (1.0f / 16777216.0f);
            const float yi = c->prev_i + t * (xi - c->prev_i);
            const float yq = c->prev_q + t * (xq - c->prev_q);
            const uint64_t clipped_before = c->clipped;
            const float si = yi * c->scale, sq = yq * c->scale;
            out[2 * n_out] = to_u8(si, &c->clipped);
            out[2 * n_out + 1] = to_u8(sq, &c->clipped);
            ++n_out;
            if (c->auto_rms > 0.f) {
                c->pow_acc += si * si + sq * sq;
                c->clip_window += (uint32_t)(c->clipped - clipped_before);
                if (++c->pow_n >= 1024u) {
                    auto_gain(c);
                }
            }
            c->frac_q32 += c->step_q32;
        }
        c->have_cur = false;
        c->frac_q32 -= one;
        c->prev_i = xi;
        c->prev_q = xq;
    }
done:
    if (consumed) {
        *consumed = k;
    }
    c->in_count += k;
    c->out_count += n_out;
    return n_out;
}
