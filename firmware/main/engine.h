// SPDX-License-Identifier: MIT OR Apache-2.0
//
// The sample engine: owns the front end, turns its output into cu8 IQ at the
// client's rate, and hands fixed-size blocks to the rtl_tcp sender through a
// free/full queue pair. Runs as one task pinned to core 1; everything else
// talks to it through engine_* calls that post messages.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "frontend.h"

#define ENGINE_BLOCK_BYTES 8192u

typedef struct {
    uint32_t len;
    uint8_t data[ENGINE_BLOCK_BYTES];
} engine_block_t;

typedef struct {
    // front end
    const char *frontend;
    const char *frontend_desc;
    const char *chip;        // detected radio chip ("SX1272", ...) or NULL
    const char *board;
    bool frontend_ok;
    bool native_iq;
    // client / tuning
    bool client;
    uint32_t rate_hz;
    uint32_t max_rate_hz;    // highest client rate this front end and link can feed
    bool rate_too_high;      // the client asked for more: its stream has gaps
    uint32_t center_hz;
    uint32_t listen_hz;
    int32_t lo_offset_hz;    // native IQ: the chip's LO sits this far from center_hz
    uint32_t fe_min_hz, fe_max_hz; // the radio's tunable range (0, 0: not reported)
    bool freq_out_of_range;  // the radio is parked outside it: noise only
    int32_t carrier_offset_hz;
    bool carrier_in_span;
    int32_t ppm;
    bool agc;
    int gain_tenth_db;
    const char *profile;
    const char *mode;
    const char *scan_state;
    // signal
    float rssi_dbm;
    float floor_dbm;
    float snr_db;
    uint8_t amplitude;
    int32_t afc_hz;
    float duty;
    // throughput / health
    uint32_t edges_per_s;
    uint32_t edge_overflows;
    uint64_t samples_out;
    uint32_t blocks_queued;
    uint32_t blocks_total;
    uint32_t blocks_dropped;
    uint32_t stalls;
    float cpu_load;          // fraction of core 1 spent rendering
    uint32_t iq_clipped;
    float iq_scale;
    double iq_in_rate;
    uint32_t uptime_s;
} engine_status_t;

esp_err_t engine_start(void);

// rtl_tcp side.
void engine_set_client(bool connected);
void engine_rtltcp_command(uint8_t id, uint32_t param);
engine_block_t *engine_take_block(TickType_t wait);
void engine_return_block(engine_block_t *b);
const frontend_t *engine_frontend(void);

// Web UI side.
void engine_settings_changed(void);
void engine_afc_reset(void);
void engine_rescan(void);
void engine_get_status(engine_status_t *out);
const fe_profile_t *engine_profiles(size_t *count);
