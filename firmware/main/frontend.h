// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Front-end contract. Two kinds of hardware feed the same rtl_tcp server:
//
//  FE_KIND_EDGES  the chip only exposes its demodulator decision (SX127x DIO2
//                 in continuous FSK, packet FIFOs re-clocked into bits). The
//                 engine rebuilds IQ with the resynthesizer (fox/synth.h).
//  FE_KIND_IQ     the chip exposes complex baseband (LR2021 raw CS16 route,
//                 ESP32 Wi-Fi baseband capture). The engine resamples to the
//                 client's exact rate and scales to cu8 (fox/iqconv.h).
//
// Every call is made from the engine task (pinned to core 1), so front ends
// need no locking. Edge timestamps use the engine clock (CPU cycle counter of
// core 1, see clock.h); an EDGES front end that captures in an ISR must
// install that ISR from init(), which runs on core 1.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "fox/edges.h"

typedef enum { FE_KIND_EDGES = 0, FE_KIND_IQ = 1 } fe_kind_t;

// Receiver profile: what the channel filter and the resynthesizer assume.
typedef struct {
    const char *name;
    uint32_t rxbw_hz;      // chip channel filter (single-sided, SX127x convention)
    uint32_t bitrate;      // informative for chips that use it
    uint32_t deviation_hz; // resynthesis deviation
    uint32_t shape_us;     // resynthesis smoothing
} fe_profile_t;

typedef struct frontend {
    const char *name;        // short id shown in status/mDNS ("sx1276", ...)
    const char *description;
    fe_kind_t kind;
    uint32_t gain_count;     // reported in the rtl_tcp greeting
    const int *gain_ladder;  // tenths of a dB, ascending, gain_count entries

    esp_err_t (*init)(void);
    // Absolute RF frequency the chip should listen on (already corrected for
    // crystal ppm and AFC by the engine). `big_hop` = retune/scan (restart RX),
    // otherwise a small AFC nudge.
    esp_err_t (*tune)(uint32_t hz, bool big_hop);
    esp_err_t (*set_gain)(bool agc, int tenth_db);
    esp_err_t (*set_profile)(const fe_profile_t *p);
    bool (*read_rssi)(float *dbm);
    // Called every engine tick with the current engine time (ticks).
    void (*poll)(uint64_t now);

    // Optional, valid after init(): the tunable range of the chip found, and
    // its name ("SX1272", "SX1276", ...). The engine keeps its idle frequency
    // inside the range and flags client frequencies outside it.
    void (*range)(uint32_t *lo_hz, uint32_t *hi_hz);
    const char *(*chip)(void);

    // FE_KIND_EDGES
    fox_edge_ring_t *(*edges)(void);

    // FE_KIND_IQ: copy up to `max_pairs` int16 I/Q pairs that are ready;
    // `rate_hz` receives the measured input rate.
    size_t (*read_iq)(int16_t *buf, size_t max_pairs, double *rate_hz);
    // FE_KIND_IQ: tune the chip this far from the client's centre; the engine
    // shifts the IQ back (fox_iqconv_set_shift), so the client still sees its
    // centre frequency at DC. Keeps a signal at the centre off the chip's DC
    // and its mixer images. 0: tune to the centre.
    int32_t lo_offset_hz;
} frontend_t;

extern const frontend_t fe_sx127x;
extern const frontend_t fe_testgen_edges;
extern const frontend_t fe_testgen_iq;
extern const frontend_t fe_lr2021;

// LR2021 session counters for the status page.
void fe_lr2021_stats(uint32_t *sessions, uint32_t *losses, uint32_t *errors, uint32_t *drops,
                     uint16_t *peak_level, uint8_t *gain_step, int *last_err);
