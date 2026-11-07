// SPDX-License-Identifier: MIT OR Apache-2.0
#include "sx_emul.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

int sx_emul_init(sx_emul_t *e, const sx_emul_config_t *cfg)
{
    memset(e, 0, sizeof(*e));
    e->cfg = *cfg;
    // Windowed-sinc low-pass at RxBw (single-sided), Blackman window. Length
    // scales with the fractional bandwidth so the skirt is ~RxBw wide.
    int n = (int)lrint(4.0 * cfg->in_rate_hz / cfg->rxbw_ssb_hz) | 1;
    if (n < 31) n = 31;
    if (n > 1023) n = 1023;
    e->ntaps = n;
    e->taps = calloc((size_t)n, sizeof(float));
    e->hist_i = calloc((size_t)n, sizeof(float));
    e->hist_q = calloc((size_t)n, sizeof(float));
    if (!e->taps || !e->hist_i || !e->hist_q) {
        return -1;
    }
    const double fc = cfg->rxbw_ssb_hz / cfg->in_rate_hz;
    const int m = n - 1;
    double sum = 0;
    for (int i = 0; i < n; ++i) {
        double k = i - m / 2.0;
        double sinc = (k == 0) ? 2 * fc : sin(2 * M_PI * fc * k) / (M_PI * k);
        double w = 0.42 - 0.5 * cos(2 * M_PI * i / m) + 0.08 * cos(4 * M_PI * i / m);
        e->taps[i] = (float)(sinc * w);
        sum += e->taps[i];
    }
    for (int i = 0; i < n; ++i) {
        e->taps[i] = (float)(e->taps[i] / sum);
    }
    sx_emul_set_lo(e, cfg->lo_hz);
    e->rng = 0x1234567u;
    e->rssi_dbm = -127.f;
    return 0;
}

void sx_emul_free(sx_emul_t *e)
{
    free(e->taps);
    free(e->hist_i);
    free(e->hist_q);
    e->taps = e->hist_i = e->hist_q = NULL;
}

void sx_emul_set_lo(sx_emul_t *e, double lo_hz)
{
    e->cfg.lo_hz = lo_hz;
    e->nco_inc = -2 * M_PI * lo_hz / e->cfg.in_rate_hz;
}

uint64_t sx_emul_now(const sx_emul_t *e)
{
    return (uint64_t)((double)e->n * (double)e->cfg.tick_hz / e->cfg.in_rate_hz);
}

float sx_emul_rssi(const sx_emul_t *e)
{
    return e->rssi_dbm;
}

static double urand(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return (double)x / 4294967296.0;
}

bool sx_emul_process(sx_emul_t *e, const float *iq, size_t n, fox_edge_ring_t *ring)
{
    bool ok = true;
    const int nt = e->ntaps;
    const uint32_t pow_win = (uint32_t)(e->cfg.in_rate_hz / 1000.0);
    for (size_t k = 0; k < n; ++k) {
        // LO mix.
        const float c = (float)cos(e->nco_phase), s = (float)sin(e->nco_phase);
        e->nco_phase += e->nco_inc;
        if (e->nco_phase > M_PI) e->nco_phase -= 2 * M_PI;
        if (e->nco_phase < -M_PI) e->nco_phase += 2 * M_PI;
        const float xi = iq[2 * k], xq = iq[2 * k + 1];
        e->hist_i[e->hpos] = xi * c - xq * s;
        e->hist_q[e->hpos] = xi * s + xq * c;
        // Channel filter.
        float yi = 0, yq = 0;
        int idx = e->hpos;
        for (int t = 0; t < nt; ++t) {
            yi += e->taps[t] * e->hist_i[idx];
            yq += e->taps[t] * e->hist_q[idx];
            if (--idx < 0) idx = nt - 1;
        }
        if (++e->hpos == nt) e->hpos = 0;

        // RSSI.
        e->pow_acc += (double)yi * yi + (double)yq * yq;
        if (++e->pow_n >= pow_win) {
            double p = e->pow_acc / e->pow_n;
            e->rssi_dbm = (float)(e->cfg.rssi_ref_dbm + 10.0 * log10(p + 1e-20));
            e->pow_acc = 0;
            e->pow_n = 0;
        }

        // FM discriminator + slicer with interpolated crossing time.
        const float re = yi * e->prev_i + yq * e->prev_q;
        const float im = yq * e->prev_i - yi * e->prev_q;
        const float d = atan2f(im, re);
        e->prev_i = yi;
        e->prev_q = yq;
        const uint32_t lvl = d > 0.f ? 1u : 0u;
        if (!e->primed) {
            e->level = lvl;
            e->primed = true;
            ok &= fox_edge_push(ring, (uint32_t)sx_emul_now(e), lvl);
        } else if (lvl != e->level) {
            double frac = (e->prev_d != d) ? (double)e->prev_d / ((double)e->prev_d - d) : 0.5;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            double t_s = ((double)e->n - 1.0 + frac) / e->cfg.in_rate_hz;
            if (e->cfg.jitter_us > 0) {
                t_s += (urand(&e->rng) * 2.0 - 1.0) * e->cfg.jitter_us * 1e-6;
            }
            if (t_s < 0) t_s = 0;
            uint64_t ticks = (uint64_t)(t_s * (double)e->cfg.tick_hz);
            ok &= fox_edge_push(ring, (uint32_t)ticks, lvl);
            e->level = lvl;
        }
        e->prev_d = d;
        e->n++;
    }
    return ok;
}
