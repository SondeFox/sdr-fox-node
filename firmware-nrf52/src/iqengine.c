// SPDX-License-Identifier: MIT OR Apache-2.0
#include "iqengine.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "fox/iqconv.h"
#include "fox/iqpass.h"
#include "fox/rtltcp.h"
#include "hw.h"
#include "log.h"
#include "lr20xx.h"
#include "radio.h"

#define RING_BYTES 65536u // ~130 ms of cu8 at 250 kS/s
#define DEFAULT_CENTER_HZ 403000000u

static uint8_t s_ring[RING_BYTES] __attribute__((aligned(4)));
static volatile uint32_t s_head; // SWI0 (producer)
static volatile uint32_t s_tail; // main loop (consumer)
static volatile uint64_t s_dropped;
static volatile uint64_t s_out_pairs;

static fox_iqpass_t s_pass;
static fox_iqconv_t s_conv;
static volatile bool s_resample;
static volatile bool s_client;
static uint8_t s_scratch[2 * 512];

// Client-facing state (main loop).
static node_settings_t s_cfg;
static uint32_t s_rate = IQ_NATIVE_RATE;
static uint32_t s_center = DEFAULT_CENTER_HZ;
static uint32_t s_tuned;
static int32_t s_client_ppm;
static bool s_agc = true;
static int s_gain = 0;
static bool s_retune;
static bool s_regain;

// rtl_tcp gain in tenths of a dB -> LR2021 step (R2.25 table), as on the W12.
static const int s_ladder[13] = {-80, -20, 40, 90, 140, 183, 225, 280, 325, 380, 433, 475, 535};

uint32_t iqengine_gain_count(void) { return 13; }

static uint8_t step_for_tenth_db(int tenth)
{
    int best = 0;
    for (int i = 1; i < 13; ++i) {
        if (abs(s_ladder[i] - tenth) < abs(s_ladder[best] - tenth)) {
            best = i;
        }
    }
    return (uint8_t)(best + 1);
}

static uint8_t configured_step(void)
{
    return s_cfg.lr_gain_step <= 13 ? s_cfg.lr_gain_step : 12;
}

static uint8_t current_step(void)
{
    return s_agc ? configured_step() : step_for_tenth_db(s_gain);
}

static uint32_t corrected(uint32_t hz)
{
    const double ppm = (double)s_client_ppm + (double)s_cfg.ppm_trim;
    return (uint32_t)llround((double)hz / (1.0 + ppm * 1e-6));
}

static uint32_t max_rate(void) { return IQ_NATIVE_RATE; }

static bool rate_too_high(uint32_t r) { return r > max_rate() + max_rate() / 4; }

// ------------------------------------------------------------ producer

static size_t ring_room(void)
{
    return RING_BYTES - (s_head - __atomic_load_n(&s_tail, __ATOMIC_ACQUIRE));
}

// Contiguous writable span at the head, at most `want` bytes (even).
static uint8_t *ring_span(size_t want, size_t *got)
{
    size_t room = ring_room();
    const uint32_t h = s_head & (RING_BYTES - 1);
    size_t span = RING_BYTES - h;
    if (span > room) span = room;
    if (span > want) span = want;
    *got = span & ~(size_t)1;
    return s_ring + h;
}

static void ring_commit(size_t n)
{
    __atomic_store_n(&s_head, s_head + (uint32_t)n, __ATOMIC_RELEASE);
}

static void emit_pass(const int16_t *pairs, size_t n)
{
    if (!s_client) {
        // No client: keep the gain loop and DC estimate running, discard.
        while (n) {
            const size_t k = n > 512 ? 512 : n;
            fox_iqpass_cs16(&s_pass, pairs, k, s_scratch);
            pairs += 2 * k;
            n -= k;
        }
        return;
    }
    while (n) {
        size_t got;
        uint8_t *dst = ring_span(2 * n, &got);
        if (got == 0) {
            s_dropped += 2 * n; // client lagging: drop the newest
            // still advance the converter state so the gain stays settled
            while (n) {
                const size_t k = n > 512 ? 512 : n;
                fox_iqpass_cs16(&s_pass, pairs, k, s_scratch);
                pairs += 2 * k;
                n -= k;
            }
            return;
        }
        const size_t k = got / 2;
        fox_iqpass_cs16(&s_pass, pairs, k, dst);
        ring_commit(2 * k);
        s_out_pairs += k;
        pairs += 2 * k;
        n -= k;
    }
}

static void emit_resample(const int16_t *pairs, size_t n)
{
    while (n) {
        size_t got = 0, used = 0, w;
        uint8_t *dst = s_client ? ring_span(sizeof(s_scratch), &got) : NULL;
        if (got) {
            w = fox_iqconv_cs16(&s_conv, pairs, n, dst, got / 2, &used);
            ring_commit(2 * w);
            s_out_pairs += w;
        } else {
            w = fox_iqconv_cs16(&s_conv, pairs, n, s_scratch, sizeof(s_scratch) / 2, &used);
            if (s_client) {
                s_dropped += 2 * w;
            }
        }
        pairs += 2 * used;
        n -= used;
        if (!used && !w) {
            break; // cannot happen with room for output; guard anyway
        }
    }
}

void radio_frame_cb(const int16_t *pairs, size_t n, bool fresh)
{
    (void)fresh;
    if (s_resample) {
        emit_resample(pairs, n);
    } else {
        emit_pass(pairs, n);
    }
}

// ------------------------------------------------------------ consumer

size_t iqengine_peek(const uint8_t **p)
{
    const uint32_t h = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
    const uint32_t t = s_tail;
    const uint32_t off = t & (RING_BYTES - 1);
    size_t n = h - t;
    if (n > RING_BYTES - off) {
        n = RING_BYTES - off;
    }
    *p = s_ring + off;
    return n;
}

void iqengine_consume(size_t n)
{
    __atomic_store_n(&s_tail, s_tail + (uint32_t)n, __ATOMIC_RELEASE);
}

void iqengine_flush(void)
{
    // Consumer side: drop everything queued (keeps pair alignment: the
    // producer only commits whole pairs).
    __atomic_store_n(&s_tail, __atomic_load_n(&s_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}

// ------------------------------------------------------------- control

static void set_scale_mode(void)
{
    NVIC_DisableIRQ(EGU0_SWI0_IRQn);
    if (s_cfg.iq_shift == 255) {
        // Automatic digital gain: noise and weak signals well above the 8-bit
        // floor, strong ones backed off before they clip (W12 defaults).
        fox_iqpass_set_auto(&s_pass, 12.f, 25000.f, 1.f / 256.f, 8.f);
        fox_iqconv_set_auto(&s_conv, 12.f, 25000.f, 1.f / 256.f, 8.f);
    } else {
        const float sc = 1.0f / (float)(1u << (s_cfg.iq_shift > 12 ? 12 : s_cfg.iq_shift));
        fox_iqpass_set_auto(&s_pass, 0.f, 1.f, sc, sc);
        s_pass.scale = sc;
        fox_iqconv_set_auto(&s_conv, 0.f, 1.f, 1.f, 1.f);
        s_conv.scale = sc;
    }
    NVIC_EnableIRQ(EGU0_SWI0_IRQn);
}

static void set_rate(uint32_t r)
{
    if (r == s_rate) {
        return;
    }
    s_rate = r;
    radio_status_t rs;
    radio_get_status(&rs);
    NVIC_DisableIRQ(EGU0_SWI0_IRQn);
    const bool resample = r != IQ_NATIVE_RATE && !rate_too_high(r);
    if (resample) {
        const float scale = s_pass.scale;
        fox_iqconv_init(&s_conv, rs.rate > 0 ? rs.rate : RADIO_NOMINAL_RATE, r, scale, 1e-3f);
    }
    s_resample = resample;
    NVIC_EnableIRQ(EGU0_SWI0_IRQn);
    set_scale_mode();
    iqengine_flush();
    log_printf("engine: rate %lu S/s (%.2f Mbit/s on the wire)%s", (unsigned long)r, r * 16.0 / 1e6,
               resample ? ", resampled from 250 kS/s" : "");
    if (rate_too_high(r)) {
        log_printf("engine: the client asked for %lu S/s, but this front end gives %lu S/s and USB carries "
                   "about 0.5 MS/s: the stream stays at %lu S/s and will look wrong. Set the client's sample "
                   "rate to %lu Hz.",
                   (unsigned long)r, (unsigned long)max_rate(), (unsigned long)max_rate(),
                   (unsigned long)max_rate());
    }
}

void iqengine_init(const node_settings_t *cfg)
{
    s_cfg = *cfg;
    fox_iqpass_init(&s_pass, 1.0f / 32.f, 1e-3f);
    fox_iqconv_init(&s_conv, RADIO_NOMINAL_RATE, IQ_NATIVE_RATE, 1.0f / 32.f, 1e-3f);
    set_scale_mode();
    s_retune = true;
}

void iqengine_apply_settings(const node_settings_t *cfg)
{
    const node_settings_t old = s_cfg;
    s_cfg = *cfg;
    if (old.iq_shift != cfg->iq_shift) {
        set_scale_mode();
    }
    if (old.ppm_trim != cfg->ppm_trim) {
        s_retune = true;
    }
    if (old.lr_gain_step != cfg->lr_gain_step && s_agc) {
        s_regain = true; // the configured step is what "auto" means
    }
}

void iqengine_client(bool connected)
{
    s_client = connected;
    iqengine_flush();
    if (!connected) {
        // A high-rate session must not outlive its client.
        set_rate(IQ_NATIVE_RATE);
        if (!s_agc) {
            s_agc = true;
            s_regain = true;
        }
    }
}

void iqengine_command(uint8_t id, uint32_t p)
{
    switch (id) {
    case FOX_RTLTCP_SET_FREQ:
        if (p != s_center) {
            s_center = p;
            s_retune = true;
        }
        break;
    case FOX_RTLTCP_SET_SAMPLE_RATE:
        if (p < 8000u || p > 3200000u) {
            log_printf("engine: ignoring sample rate %lu", (unsigned long)p);
            break;
        }
        set_rate(p);
        break;
    case FOX_RTLTCP_SET_GAIN_MODE:
        s_agc = (p == 0);
        s_regain = true;
        break;
    case FOX_RTLTCP_SET_GAIN:
        s_gain = (int)p;
        if (!s_agc) {
            s_regain = true;
        }
        break;
    case FOX_RTLTCP_SET_GAIN_BY_INDEX:
        if (p < 13) {
            s_agc = false;
            s_gain = s_ladder[p];
            s_regain = true;
        }
        break;
    case FOX_RTLTCP_SET_FREQ_CORRECTION:
        if ((int32_t)p != s_client_ppm) {
            s_client_ppm = (int32_t)p;
            s_retune = true;
        }
        break;
    default:
        break; // AGC mode, direct sampling, offset tuning, bias tee: nothing to do
    }
}

void iqengine_poll(void)
{
    if (s_retune) {
        s_retune = false;
        s_regain = false; // the new session starts at the right step
        s_tuned = corrected(s_center);
        radio_start(s_tuned, current_step());
        iqengine_flush(); // old-frequency samples are worthless now
    }
    if (s_regain) {
        s_regain = false;
        radio_set_gain(current_step());
    }
}

void iqengine_get_status(iqengine_status_t *st)
{
    memset(st, 0, sizeof(*st));
    st->client = s_client;
    st->rate_hz = s_rate;
    st->max_rate_hz = max_rate();
    st->rate_too_high = rate_too_high(s_rate);
    st->resampling = s_resample;
    st->center_hz = s_center;
    st->tuned_hz = s_tuned;
    st->ppm = s_client_ppm + s_cfg.ppm_trim;
    st->agc = s_agc;
    st->gain_tenth_db = s_agc ? 0 : s_gain;
    st->samples_out = s_out_pairs;
    st->dropped_bytes = s_dropped;
    st->queued_bytes = s_head - s_tail;
    st->iq_scale = s_resample ? s_conv.scale : s_pass.scale;
    st->iq_clipped = (uint32_t)(s_pass.clipped + s_conv.clipped);
}
