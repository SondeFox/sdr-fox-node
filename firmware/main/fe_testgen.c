// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Radio-less test front ends, for bring-up of the Wi-Fi/rtl_tcp/client path
// and for exercising both engine paths on real hardware:
//
//  testgen-edges  random 4800 bd bits as DIO2-style edges (resynthesis path).
//                 Alternates 20 s "sonde present" / 10 s "noise only" so the
//                 client's spectrum and scanner see a signal come and go.
//  testgen-iq     a CS16 FSK carrier for a virtual sonde at 403.000 MHz,
//                 generated at a deliberately wrong 249 kS/s "measured" rate
//                 (like the LR2021 raw route) so the IQ path's resampling is
//                 exercised (native-IQ path).
#include <math.h>
#include <string.h>

#include "clock.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "frontend.h"

static const char *TAG = "testgen";

static uint32_t xs(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

// ----------------------------------------------------------------- edges

#define TG_RING 2048u
static uint32_t *s_buf; // made in tge_init: no RAM for it on a board whose radio runs
static fox_edge_ring_t s_ring;
static uint64_t s_next_q16;
static uint64_t s_bit_q16, s_noise_q16;
static uint32_t s_rng = 0xA5A5F00Du;
static uint64_t s_t0;
static bool s_present;

static const int s_ladder[1] = {0};

static esp_err_t tge_init(void)
{
    if (!s_buf) {
        s_buf = heap_caps_malloc(TG_RING * sizeof(*s_buf), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); // an ISR-rate path
    }
    if (!s_buf) {
        return ESP_ERR_NO_MEM;
    }
    fox_edge_ring_init(&s_ring, s_buf, TG_RING);
    s_bit_q16 = (clock_tick_hz() << 16) / 4800u;
    s_noise_q16 = (clock_tick_hz() << 16) / 20000u;
    s_next_q16 = 0;
    s_t0 = 0;
    ESP_LOGI(TAG, "edge test generator: 4800 bd random bits, 20 s on / 10 s off");
    return ESP_OK;
}

static void tge_poll(uint64_t now)
{
    if (s_t0 == 0) {
        s_t0 = now;
        s_next_q16 = now << 16;
    }
    const uint64_t period = clock_tick_hz() * 30u;
    s_present = ((now - s_t0) % period) < clock_tick_hz() * 20u;
    while ((s_next_q16 >> 16) < now) {
        if (!fox_edge_push(&s_ring, (uint32_t)(s_next_q16 >> 16), xs(&s_rng) & 1u)) {
            break;
        }
        // Noise toggles faster and irregularly, like a slicer on noise.
        s_next_q16 += s_present ? s_bit_q16 : (s_noise_q16 / 2 + (xs(&s_rng) % s_noise_q16));
    }
}

static bool tge_rssi(float *dbm)
{
    *dbm = s_present ? -85.f : -118.f;
    return true;
}

static esp_err_t tg_tune(uint32_t hz, bool big)
{
    (void)hz;
    (void)big;
    return ESP_OK;
}

static esp_err_t tg_gain(bool agc, int t)
{
    (void)agc;
    (void)t;
    return ESP_OK;
}

static esp_err_t tg_profile(const fe_profile_t *p)
{
    (void)p;
    return ESP_OK;
}

static fox_edge_ring_t *tge_edges(void)
{
    return &s_ring;
}

const frontend_t fe_testgen_edges = {
    .name = "testgen-edges",
    .description = "test generator, resynthesis path",
    .kind = FE_KIND_EDGES,
    .gain_count = 1,
    .gain_ladder = s_ladder,
    .init = tge_init,
    .tune = tg_tune,
    .set_gain = tg_gain,
    .set_profile = tg_profile,
    .read_rssi = tge_rssi,
    .poll = tge_poll,
    .edges = tge_edges,
};

// -------------------------------------------------------------------- iq

#define IQ_RATE 249000.0 // "measured" rate, 0.4% below the nominal 250 kS/s
#define IQ_SONDE_HZ 403000000u
#define IQ_LUT 1024u

static int16_t *s_sin; // IQ_LUT entries, made in tgi_init
static uint64_t s_iq_last;
static uint64_t s_iq_frac_q16; // ticks owed, Q16
static uint32_t s_phase;
static uint32_t s_iq_rng = 0x1234ABCDu;
static uint32_t s_tuned = IQ_SONDE_HZ;
static uint32_t s_bit_ctr;
static int32_t s_sym = 1;
static int16_t *s_iq_noise; // 256 entries, made in tgi_init
static int32_t s_inc_mark, s_inc_space;

static void tgi_recalc(void)
{
    const double off = (double)((int64_t)IQ_SONDE_HZ - (int64_t)s_tuned);
    s_inc_mark = (int32_t)llround((off + 2400.0) / IQ_RATE * 4294967296.0);
    s_inc_space = (int32_t)llround((off - 2400.0) / IQ_RATE * 4294967296.0);
}

static esp_err_t tgi_init(void)
{
    if (!s_sin) {
        s_sin = heap_caps_malloc(IQ_LUT * sizeof(*s_sin), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        s_iq_noise = heap_caps_malloc(256 * sizeof(*s_iq_noise), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!s_sin || !s_iq_noise) {
        return ESP_ERR_NO_MEM;
    }
    for (uint32_t i = 0; i < IQ_LUT; ++i) {
        s_sin[i] = (int16_t)lrintf(3000.f * sinf(6.2831853f * (float)i / IQ_LUT));
    }
    for (int i = 0; i < 256; ++i) {
        // Cheap approximately-Gaussian noise: sum of four uniforms.
        int32_t a = 0;
        for (int k = 0; k < 4; ++k) a += (int32_t)(xs(&s_iq_rng) & 0x3FF) - 512;
        s_iq_noise[i] = (int16_t)(a / 3);
    }
    s_iq_last = 0;
    tgi_recalc();
    ESP_LOGI(TAG, "IQ test generator: virtual sonde at %u Hz, 4800 bd FSK, %.0f S/s",
             (unsigned)IQ_SONDE_HZ, IQ_RATE);
    return ESP_OK;
}

static esp_err_t tgi_tune(uint32_t hz, bool big)
{
    (void)big;
    s_tuned = hz;
    tgi_recalc();
    return ESP_OK;
}

static uint64_t s_now_cache;
static void tgi_poll(uint64_t now)
{
    s_now_cache = now;
}

static size_t tgi_read(int16_t *buf, size_t max_pairs, double *rate_hz)
{
    *rate_hz = IQ_RATE;
    const uint64_t now = s_now_cache;
    if (s_iq_last == 0) {
        s_iq_last = now;
        return 0;
    }
    const uint64_t ticks_per_sample_q16 = (uint64_t)((double)(clock_tick_hz() << 16) / IQ_RATE);
    s_iq_frac_q16 += (now - s_iq_last) << 16;
    s_iq_last = now;
    size_t n = (size_t)(s_iq_frac_q16 / ticks_per_sample_q16);
    if (n > max_pairs) {
        n = max_pairs; // fell behind: drop the rest, like a FIFO overflow
        s_iq_frac_q16 = 0;
    } else {
        s_iq_frac_q16 -= (uint64_t)n * ticks_per_sample_q16;
    }
    const int32_t samples_per_bit = (int32_t)(IQ_RATE / 4800.0);
    for (size_t k = 0; k < n; ++k) {
        if (++s_bit_ctr >= (uint32_t)samples_per_bit) {
            s_bit_ctr = 0;
            s_sym = (xs(&s_iq_rng) & 1u) ? 1 : -1;
        }
        s_phase += (uint32_t)(s_sym > 0 ? s_inc_mark : s_inc_space);
        const uint32_t li = s_phase >> 22;
        const uint32_t r = xs(&s_iq_rng);
        buf[2 * k] = (int16_t)(s_sin[(li + IQ_LUT / 4) & (IQ_LUT - 1)] + s_iq_noise[r & 255]);
        buf[2 * k + 1] = (int16_t)(s_sin[li] + s_iq_noise[(r >> 8) & 255]);
    }
    return n;
}

static bool tgi_rssi(float *dbm)
{
    *dbm = -80.f;
    return true;
}

const frontend_t fe_testgen_iq = {
    .name = "testgen-iq",
    .description = "test generator, native-IQ path",
    .kind = FE_KIND_IQ,
    .gain_count = 1,
    .gain_ladder = s_ladder,
    .init = tgi_init,
    .tune = tgi_tune,
    .set_gain = tg_gain,
    .set_profile = tg_profile,
    .read_rssi = tgi_rssi,
    .poll = tgi_poll,
    .read_iq = tgi_read,
};
