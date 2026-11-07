// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Sample path between the LR2021 reader and the rtl_tcp server, plus the
// client-facing tuning state (the ESP32 engine's FE_KIND_IQ subset).
//
// Conversion runs in the SWI0 interrupt as frames arrive:
//   client rate == 250 kS/s (SondeFox): fox_iqpass, DC removal + auto gain,
//     no resampling (about 1/5 of the resampler's work);
//   other rates up to 1.25 x 250 kS/s: fox_iqconv (resampler) from the
//     measured rate;
//   higher rates: the node cannot deliver them (rtl_tcp has no way to say
//     so); it keeps sending 250 kS/s and warns (rate_too_high), and resets to
//     250 kS/s when the client leaves.
// Output is a 64 KB cu8 ring; when the client lags the newest samples are
// dropped and counted.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "settings_types.h"

#define IQ_NATIVE_RATE 250000u

typedef struct {
    bool client;
    uint32_t rate_hz;
    uint32_t max_rate_hz;
    bool rate_too_high;
    bool resampling;
    uint32_t center_hz;
    uint32_t tuned_hz;
    int32_t ppm;
    bool agc;
    int gain_tenth_db;
    uint64_t samples_out;
    uint64_t dropped_bytes;
    uint32_t queued_bytes;
    float iq_scale;
    uint32_t iq_clipped;
} iqengine_status_t;

void iqengine_init(const node_settings_t *cfg);
// Live settings (gain step, IQ scale, ppm trim).
void iqengine_apply_settings(const node_settings_t *cfg);
void iqengine_client(bool connected);
void iqengine_command(uint8_t id, uint32_t param);
void iqengine_poll(void);
void iqengine_get_status(iqengine_status_t *st);
// rtl_tcp greeting: gain count of the front end.
uint32_t iqengine_gain_count(void);

// Output ring, consumed by the rtl_tcp server (main loop only).
size_t iqengine_peek(const uint8_t **p);
void iqengine_consume(size_t n);
void iqengine_flush(void);
