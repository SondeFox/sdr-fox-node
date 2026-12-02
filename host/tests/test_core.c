// SPDX-License-Identifier: MIT OR Apache-2.0
// Unit tests for foxcore. Plain C, no framework: `make test`.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fox/afc.h"
#include "fox/bits.h"
#include "fox/edges.h"
#include "fox/iqconv.h"
#include "fox/iqpass.h"
#include "fox/rtltcp.h"
#include "fox/synth.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int failures;
#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) {                                                             \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            ++failures;                                                         \
        }                                                                       \
    } while (0)
#define CHECK_NEAR(a, b, tol)                                                   \
    do {                                                                        \
        double _a = (a), _b = (b);                                              \
        if (fabs(_a - _b) > (tol)) {                                            \
            fprintf(stderr, "  FAIL %s:%d: %s=%g vs %g (tol %g)\n", __FILE__,   \
                    __LINE__, #a, _a, _b, (double)(tol));                       \
            ++failures;                                                         \
        }                                                                       \
    } while (0)

static const uint64_t TICK = 240000000ull;

// ------------------------------------------------------------- rtl_tcp

static fox_rtltcp_cmd_t got_cmds[8];
static size_t n_got;
static void collect(const fox_rtltcp_cmd_t *c, void *ctx)
{
    (void)ctx;
    if (n_got < 8) got_cmds[n_got++] = *c;
}

static void test_rtltcp(void)
{
    uint8_t g[12];
    fox_rtltcp_greeting(g, FOX_RTLTCP_TUNER_R820T, 29);
    const uint8_t want[12] = {'R', 'T', 'L', '0', 0, 0, 0, 5, 0, 0, 0, 29};
    CHECK(memcmp(g, want, 12) == 0);

    uint8_t stream[15];
    fox_rtltcp_encode(stream, FOX_RTLTCP_SET_FREQ, 403500000u);
    fox_rtltcp_encode(stream + 5, FOX_RTLTCP_SET_SAMPLE_RATE, 250000u);
    fox_rtltcp_encode(stream + 10, FOX_RTLTCP_SET_FREQ_CORRECTION, (uint32_t)-7);
    fox_rtltcp_parser_t p;
    fox_rtltcp_parser_reset(&p);
    n_got = 0;
    // Feed in awkward fragments.
    fox_rtltcp_feed(&p, stream, 3, collect, NULL);
    fox_rtltcp_feed(&p, stream + 3, 9, collect, NULL);
    fox_rtltcp_feed(&p, stream + 12, 3, collect, NULL);
    CHECK(n_got == 3);
    CHECK(got_cmds[0].id == FOX_RTLTCP_SET_FREQ && got_cmds[0].param == 403500000u);
    CHECK(got_cmds[1].id == FOX_RTLTCP_SET_SAMPLE_RATE && got_cmds[1].param == 250000u);
    CHECK((int32_t)got_cmds[2].param == -7);
    CHECK(fox_rtltcp_rate_is_rtl_legal(250000));
    CHECK(fox_rtltcp_rate_is_rtl_legal(2048000));
    CHECK(!fox_rtltcp_rate_is_rtl_legal(500000));
}

// --------------------------------------------------------------- edges

static void test_edges(void)
{
    uint32_t buf[8];
    fox_edge_ring_t r;
    fox_edge_ring_init(&r, buf, 8);
    for (int i = 0; i < 8; ++i) CHECK(fox_edge_push(&r, (uint32_t)(i * 10), (uint32_t)(i & 1)));
    CHECK(!fox_edge_push(&r, 100, 0));
    CHECK(r.overflows == 1);
    uint32_t e;
    CHECK(fox_edge_peek(&r, &e) && fox_edge_level(e) == 0);
    fox_edge_pop(&r);
    CHECK(fox_edge_peek(&r, &e) && fox_edge_level(e) == 1 && (e & ~1u) == 10);
    CHECK(fox_edge_count(&r) == 7);
    fox_edge_flush(&r);
    CHECK(fox_edge_count(&r) == 0);

    // 64-bit extension across a 32-bit wrap.
    const uint64_t ref = (1ull << 32) + 1000; // just after the wrap
    const uint32_t before = 0xFFFFFF00u;      // edge just before the wrap
    CHECK(fox_edge_extend(before, ref) == (1ull << 32) - 256);
    CHECK(fox_edge_extend(2000u, ref) == (1ull << 32) + 2000);
}

// --------------------------------------------------------------- synth

// Mean instantaneous frequency (Hz) of cu8 IQ over [a, b).
static double mean_freq(const uint8_t *iq, size_t a, size_t b, double rate)
{
    double acc = 0;
    for (size_t n = a + 1; n < b; ++n) {
        double i0 = iq[2 * (n - 1)] - 127.5, q0 = iq[2 * (n - 1) + 1] - 127.5;
        double i1 = iq[2 * n] - 127.5, q1 = iq[2 * n + 1] - 127.5;
        acc += atan2(q1 * i0 - i1 * q0, i1 * i0 + q1 * q0);
    }
    return acc / (double)(b - a - 1) * rate / (2 * M_PI);
}

static void test_synth_frequency_and_pacing(void)
{
    static fox_synth_t s;
    static uint32_t rb[64];
    fox_edge_ring_t r;
    fox_edge_ring_init(&r, rb, 64);
    fox_synth_config_t c = {.out_rate_hz = 250000, .tick_hz = TICK, .offset_hz = 50000,
                            .deviation_hz = 10000, .shape_us = 20, .amplitude = 100,
                            .noise_sigma = 0, .seed = 1};
    fox_synth_init(&s, &c, 0);
    // Level 1 for the first 10 ms, level 0 for the next 10 ms.
    fox_edge_push(&r, 0, 1);
    fox_edge_push(&r, (uint32_t)(TICK / 100), 0);
    static uint8_t out[2 * 250000];
    size_t n = fox_synth_render(&s, &r, TICK / 50, out, 250000);
    CHECK(n == 5000); // 20 ms at 250 kS/s, exactly
    CHECK_NEAR(mean_freq(out, 100, 2400, 250000), 60000, 30);
    CHECK_NEAR(mean_freq(out, 2600, 4900, 250000), 40000, 30);
    CHECK(s.st.edges == 2);

    // Pacing over a long run with a non-integer ticks-per-sample ratio.
    fox_synth_set_rate(&s, 1800000, 0);
    size_t total = 0;
    for (uint64_t t = 1; t <= 100; ++t) {
        total += fox_synth_render(&s, &r, t * TICK / 100, out, 250000);
    }
    // Q16 tick step truncation may add one sample per second (0.04 ppm).
    CHECK_NEAR((double)total, 1800000, 1);
}

static void test_synth_edge_timing(void)
{
    static fox_synth_t s;
    static uint32_t rb[4096];
    fox_edge_ring_t r;
    fox_edge_ring_init(&r, rb, 4096);
    // No shaping, big deviation: the sign of the instantaneous frequency
    // must switch within one sample of each edge.
    fox_synth_config_t c = {.out_rate_hz = 250000, .tick_hz = TICK, .offset_hz = 0,
                            .deviation_hz = 40000, .shape_us = 0, .amplitude = 110,
                            .noise_sigma = 0, .seed = 3};
    fox_synth_init(&s, &c, 0);
    // 4800 baud alternating pattern.
    const uint64_t bit_ticks = TICK / 4800;
    for (int k = 0; k < 480; ++k) fox_edge_push(&r, (uint32_t)(k * bit_ticks), (uint32_t)(k & 1));
    static uint8_t out[2 * 25000];
    size_t n = fox_synth_render(&s, &r, TICK / 10, out, 25000);
    CHECK(n == 25000);
    int bad = 0;
    for (size_t i = 2; i < n; ++i) {
        double f = mean_freq(out, i - 1, i + 1, 250000);
        double t = (double)i / 250000.0;
        int bit = (int)floor(t * 4800.0);
        double frac = t * 4800.0 - bit;
        if (frac < 0.03 || frac > 0.97) continue; // within ~1 sample of an edge
        int want = bit & 1;
        if ((f > 0) != want) ++bad;
    }
    CHECK(bad == 0);
}

static void test_synth_spectrum_occupancy(void)
{
    // A 4800 bd random FSK at +/-2.4 kHz must stay inside +/-12.5 kHz (the
    // client's default 25 kHz channel) after shaping.
    static fox_synth_t s;
    static uint32_t rb[8192];
    fox_edge_ring_t r;
    fox_edge_ring_init(&r, rb, 8192);
    fox_synth_config_t c = {.out_rate_hz = 250000, .tick_hz = TICK, .offset_hz = 0,
                            .deviation_hz = 2400, .shape_us = 20, .amplitude = 100,
                            .noise_sigma = 0, .seed = 9};
    fox_synth_init(&s, &c, 0);
    uint32_t rng = 77;
    const uint64_t bit_ticks = TICK / 4800;
    for (int k = 0; k < 4800; ++k) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        fox_edge_push(&r, (uint32_t)(k * bit_ticks), rng & 1u);
    }
    enum { N = 250000 };
    static uint8_t out[2 * N];
    size_t n = fox_synth_render(&s, &r, TICK, out, N);
    CHECK(n == N);
    // Power outside +/-12.5 kHz via a crude DFT over a 4096-sample frame grid.
    const int F = 1024;
    double in_band = 0, out_band = 0;
    for (int frame = 0; frame < 32; ++frame) {
        const uint8_t *x = out + 2 * (size_t)(frame * F * 4);
        for (int k = 0; k < F; ++k) {
            double re = 0, im = 0;
            for (int m = 0; m < F; ++m) {
                double w = 0.5 - 0.5 * cos(2 * M_PI * m / F);
                double a = -2 * M_PI * k * m / F;
                double xi = (x[2 * m] - 127.5) * w, xq = (x[2 * m + 1] - 127.5) * w;
                re += xi * cos(a) - xq * sin(a);
                im += xi * sin(a) + xq * cos(a);
            }
            double f = (k < F / 2 ? k : k - F) * 250000.0 / F;
            double p = re * re + im * im;
            if (fabs(f) <= 12500) in_band += p; else out_band += p;
        }
    }
    double ratio_db = 10 * log10(out_band / in_band);
    fprintf(stderr, "  out-of-channel power: %.1f dB\n", ratio_db);
    CHECK(ratio_db < -20);
}

// ----------------------------------------------------------------- bits

static void test_bitclock(void)
{
    static uint32_t rb[64];
    fox_edge_ring_t r;
    fox_edge_ring_init(&r, rb, 64);
    fox_bitclock_t bc;
    fox_bitclock_init(&bc, TICK, 4800, 1000);
    const uint8_t bytes[] = {0xF0, 0x0F}; // 1111 0000 0000 1111
    size_t pushed = fox_bitclock_push(&bc, &r, bytes, 16, true);
    CHECK(pushed == 3); // initial 1, ->0 at bit 4, ->1 at bit 12
    uint32_t e;
    fox_edge_peek(&r, &e); fox_edge_pop(&r);
    CHECK(fox_edge_level(e) == 1 && (e & ~1u) == 1000);
    fox_edge_peek(&r, &e); fox_edge_pop(&r);
    CHECK(fox_edge_level(e) == 0);
    CHECK_NEAR((double)(e & ~1u), 1000 + 4.0 * TICK / 4800, 2);
    fox_edge_peek(&r, &e);
    CHECK_NEAR((double)(e & ~1u), 1000 + 12.0 * TICK / 4800, 2);
}

// ------------------------------------------------------------------ afc

static void test_afc_converges(void)
{
    // Model: carrier at +1800 Hz from the LO with 2400 Hz deviation and
    // balanced data. Fraction of time above the LO for symbol s=+/-1 at
    // offset e is clamp((e + s*D)/D); duty = mean over both symbols.
    fox_afc_t a;
    fox_afc_init(&a, 0.35f, 0.01f, 20000);
    const double D = 2400, true_off = 1800;
    for (int i = 0; i < 40; ++i) {
        double e = true_off - a.correction_hz; // residual seen by the slicer
        double up = (e + D) > 0 ? 1 : 0, dn = (e - D) > 0 ? 1 : 0;
        // Soften with a little noise-induced spread around the threshold.
        double duty = 0.5 * (up + dn);
        if (fabs(e) < D) duty = 0.5 + 0.5 * e / D;
        fox_afc_update(&a, (float)duty, (uint32_t)D);
    }
    CHECK_NEAR(a.correction_hz, true_off, 60);
}

static void test_snr_amplitude(void)
{
    fox_snr_t t;
    fox_snr_init(&t, 0.2f);
    float snr = 0;
    for (int i = 0; i < 2000; ++i) snr = fox_snr_update(&t, -120.f, 0.001f);
    CHECK_NEAR(snr, 0, 0.5);
    for (int i = 0; i < 200; ++i) snr = fox_snr_update(&t, -95.f, 0.001f);
    CHECK_NEAR(snr, 25, 1.0);
    CHECK(fox_amplitude_for_snr(-3, 24, 100) == 24);
    CHECK(fox_amplitude_for_snr(40, 24, 100) == 100);
    uint8_t mid = fox_amplitude_for_snr(15, 24, 100);
    CHECK(mid > 24 && mid < 100);
}

// --------------------------------------------------------------- iqconv

static void test_iqconv(void)
{
    // 250 kS/s nominal source actually running 0.5% slow -> exact 250 kS/s.
    const double in_rate = 248750, out_rate = 250000;
    fox_iqconv_t c;
    fox_iqconv_init(&c, in_rate, out_rate, 1.0f / 64.f, 1e-3f);
    enum { N = 248750 };
    int16_t *in = malloc(sizeof(int16_t) * 2 * N);
    for (int n = 0; n < N; ++n) {
        double ph = 2 * M_PI * 10000.0 * n / in_rate;
        in[2 * n] = (int16_t)(500 + 6000 * cos(ph)); // with a DC offset
        in[2 * n + 1] = (int16_t)(-300 + 6000 * sin(ph));
    }
    // Feed 1000-pair chunks into small, odd-sized output windows so the
    // "output full, re-feed the rest" path is exercised constantly.
    static uint8_t out[2 * 260000];
    size_t got = 0;
    for (int off = 0; off < N;) {
        size_t m = N - off < 1000 ? (size_t)(N - off) : 1000;
        size_t used = 0;
        size_t room = 333;
        if (room > 260000 - got) room = 260000 - got;
        got += fox_iqconv_cs16(&c, in + 2 * off, m, out + 2 * got, room, &used);
        off += (int)used;
    }
    CHECK_NEAR((double)got, out_rate, 3);
    // Tone must land at exactly 10 kHz at the *output* rate.
    CHECK_NEAR(mean_freq(out, 20000, (size_t)got - 10, out_rate), 10000, 5);
    double mi = 0, mq = 0;
    for (size_t n = 20000; n < got; ++n) { mi += out[2 * n] - 128; mq += out[2 * n + 1] - 128; }
    CHECK_NEAR(mi / (double)(got - 20000), 0, 1.0);
    CHECK_NEAR(mq / (double)(got - 20000), 0, 1.0);
    CHECK(c.clipped == 0);
    // Continuity: no phase jumps at window boundaries (tone is 10 kHz, so the
    // per-sample phase step is constant; any skipped/duplicated input shows).
    int jumps = 0;
    for (size_t n = 20001; n + 1 < got; ++n) {
        double f = mean_freq(out, n - 1, n + 1, out_rate);
        if (fabs(f - 10000) > 2500) ++jumps;
    }
    CHECK(jumps == 0);
    free(in);
}

// LR2021 with its LO 10 kHz below the client's centre: a carrier at the
// centre arrives at +10 kHz with the chip's DC at 0. After the -10 kHz shift
// the carrier must sit still at DC, and the removed DC must not reappear at
// -10 kHz (|out| would ripple), across odd output windows and a rate update.
static void test_iqconv_shift(void)
{
    const double in_rate = 249985.7, out_rate = 250000;
    fox_iqconv_t c;
    fox_iqconv_init(&c, in_rate, out_rate, 1.0f / 64.f, 1e-3f);
    fox_iqconv_set_shift(&c, -10000.f);
    enum { N = 250000 };
    int16_t *in = malloc(sizeof(int16_t) * 2 * N);
    for (int n = 0; n < N; ++n) {
        double ph = 2 * M_PI * 10000.0 * n / in_rate + 0.3;
        in[2 * n] = (int16_t)(500 + 6000 * cos(ph));
        in[2 * n + 1] = (int16_t)(-300 + 6000 * sin(ph));
    }
    static uint8_t out[2 * 260000];
    size_t got = 0;
    for (int off = 0; off < N;) {
        if (off >= N / 2 && off < N / 2 + 1000) {
            fox_iqconv_set_rates(&c, in_rate, out_rate); // as the engine does on a rate update
        }
        size_t m = N - off < 1000 ? (size_t)(N - off) : 1000;
        size_t used = 0;
        size_t room = 333;
        if (room > 260000 - got) room = 260000 - got;
        got += fox_iqconv_cs16(&c, in + 2 * off, m, out + 2 * got, room, &used);
        off += (int)used;
    }
    CHECK_NEAR((double)got, out_rate * N / in_rate, 3);
    CHECK_NEAR(mean_freq(out, 20000, got - 10, out_rate), 0, 2);
    double sum = 0, sum2 = 0;
    size_t cnt = 0;
    int jumps = 0;
    for (size_t n = 20000; n < got; ++n) {
        double i = out[2 * n] - 128.0, q = out[2 * n + 1] - 128.0;
        double a = sqrt(i * i + q * q);
        sum += a;
        sum2 += a * a;
        ++cnt;
        if (n + 1 < got && fabs(mean_freq(out, n - 1, n + 1, out_rate)) > 2500) ++jumps;
    }
    // A carrier held still at DC quantizes to the same cu8 pair every sample,
    // so the variance can round to just below zero.
    double mean = sum / cnt, var = sum2 / cnt - mean * mean, sd = var > 0 ? sqrt(var) : 0;
    CHECK_NEAR(mean, 6000.0 / 64.0, 1.5); // 93.75 LSB
    if (sd >= 1.0) fprintf(stderr, "  shift: mean %.2f sd %.2f LSB\n", mean, sd);
    CHECK(sd < 1.0);                      // DC left in would ripple by ~9 LSB
    CHECK(jumps == 0);
    CHECK(c.clipped == 0);
    // Shift off again: the tone is back at +10 kHz.
    fox_iqconv_set_shift(&c, 0.f);
    got = 0;
    for (int off = 0; off < N / 2;) {
        size_t used = 0;
        got += fox_iqconv_cs16(&c, in + 2 * off, (size_t)(N / 2 - off), out + 2 * got, 130000 - got, &used);
        off += (int)used;
        if (!used) break;
    }
    CHECK_NEAR(mean_freq(out, 10, got - 10, out_rate), 10000.0, 5);
    free(in);
}

// --------------------------------------------------------------- iqpass

static uint32_t lcg_state = 12345u;
static double gauss(void)
{
    // Box-Muller from a fixed LCG: reproducible noise.
    lcg_state = lcg_state * 1664525u + 1013904223u;
    double u1 = ((lcg_state >> 8) + 1.0) / 16777217.0;
    lcg_state = lcg_state * 1664525u + 1013904223u;
    double u2 = (lcg_state >> 8) / 16777216.0;
    return sqrt(-2 * log(u1)) * cos(2 * M_PI * u2);
}

static void test_iqpass(void)
{
    enum { N = 250000 };
    int16_t *in = malloc(sizeof(int16_t) * 2 * N);
    uint8_t *a = malloc(2 * N), *b = malloc(2 * N);
    // 1. Fixed scale: same samples as the resampler at equal rates (which
    //    lags by one input sample), within rounding.
    for (int n = 0; n < N; ++n) {
        double ph = 2 * M_PI * 10000.0 * n / 250000.0;
        in[2 * n] = (int16_t)(500 + 6000 * cos(ph));
        in[2 * n + 1] = (int16_t)(-300 + 6000 * sin(ph));
    }
    fox_iqpass_t p;
    fox_iqpass_init(&p, 1.0f / 64.f, 1e-3f);
    for (int off = 0; off < N; off += 777) {
        size_t m = N - off < 777 ? (size_t)(N - off) : 777;
        fox_iqpass_cs16(&p, in + 2 * off, m, a + 2 * off);
    }
    fox_iqconv_t c;
    fox_iqconv_init(&c, 250000, 250000, 1.0f / 64.f, 1e-3f);
    size_t got = 0;
    for (int off = 0; off < N;) {
        size_t used = 0;
        got += fox_iqconv_cs16(&c, in + 2 * off, (size_t)(N - off), b + 2 * got, (size_t)N - got, &used);
        off += (int)used;
        if (!used) break;
    }
    CHECK(got == N - 1);
    // Once the DC estimates have settled (20 time constants; iqpass moves its
    // estimate per block, iqconv per sample, so the transients differ).
    int worst = 0;
    for (size_t n = 20000; n + 1 < got; ++n) {
        int d1 = abs((int)a[2 * n] - (int)b[2 * n]), d2 = abs((int)a[2 * n + 1] - (int)b[2 * n + 1]);
        if (d1 > worst) worst = d1;
        if (d2 > worst) worst = d2;
    }
    if (worst > 1) fprintf(stderr, "  iqpass vs iqconv: worst %d LSB\n", worst);
    CHECK(worst <= 1);
    CHECK(p.count == N && p.clipped == 0);
    CHECK_NEAR(mean_freq(a, 20000, N - 10, 250000), 10000, 5);
    // 2. Automatic gain on LR2021-like noise (a few counts RMS) settles at
    //    ~12 LSB RMS around 128, with DC removed.
    fox_iqpass_init(&p, 1.0f / 32.f, 1e-3f);
    fox_iqpass_set_auto(&p, 12.f, 25000.f, 1.f / 256.f, 8.f);
    for (int n = 0; n < N; ++n) {
        in[2 * n] = (int16_t)lrint(40 + 3.0 * gauss());
        in[2 * n + 1] = (int16_t)lrint(-25 + 3.0 * gauss());
    }
    for (int off = 0; off < N; off += 512) fox_iqpass_cs16(&p, in + 2 * off, 512, a + 2 * off);
    double acc = 0, mi = 0;
    for (int n = N / 2; n < N; ++n) {
        double i = a[2 * n] - 128.0, q = a[2 * n + 1] - 128.0;
        acc += i * i + q * q;
        mi += i;
    }
    double rms = sqrt(acc / (N / 2));
    CHECK_NEAR(rms, 12.0, 2.0);
    CHECK_NEAR(mi / (N / 2), 0.0, 1.0);
    CHECK(p.scale > 1.5f && p.scale <= 8.f);
    // 3. A strong signal arriving: the gain backs off within a few blocks
    //    and clipping stops.
    for (int n = 0; n < N; ++n) {
        double ph = 2 * M_PI * 7000.0 * n / 250000.0;
        in[2 * n] = (int16_t)(20000 * cos(ph));
        in[2 * n + 1] = (int16_t)(20000 * sin(ph));
    }
    fox_iqpass_cs16(&p, in, 25000, a);
    uint64_t clipped_settled = p.clipped;
    fox_iqpass_cs16(&p, in + 2 * 25000, N - 25000, a + 2 * 25000);
    CHECK(p.clipped - clipped_settled < (N - 25000) / 1000);
    CHECK(p.scale < 0.01f);
    free(in);
    free(a);
    free(b);
}

int main(void)
{
    struct { const char *name; void (*fn)(void); } tests[] = {
        {"rtltcp", test_rtltcp},
        {"edges", test_edges},
        {"synth_frequency_and_pacing", test_synth_frequency_and_pacing},
        {"synth_edge_timing", test_synth_edge_timing},
        {"synth_spectrum_occupancy", test_synth_spectrum_occupancy},
        {"bitclock", test_bitclock},
        {"afc_converges", test_afc_converges},
        {"snr_amplitude", test_snr_amplitude},
        {"iqconv", test_iqconv},
        {"iqconv_shift", test_iqconv_shift},
        {"iqpass", test_iqpass},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int before = failures;
        tests[i].fn();
        fprintf(stderr, "%s %s\n", failures == before ? "ok  " : "FAIL", tests[i].name);
    }
    fprintf(stderr, "%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures,
            failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
