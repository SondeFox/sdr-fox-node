// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Tracker mode: decode radiosondes on the node itself.
//
// With no rtl_tcp client connected the engine hands the front end's raw IQ to
// this module instead of converting it for the wire; a decoder task runs it
// through libsonde (SondeFox's decoder core, built in its embedded numeric
// profile) and keeps a table of the sondes heard. A client on port 1234 always
// wins: the engine stops feeding the tracker the moment one connects and
// resumes when it leaves.
//
// libsonde is not part of this repository. The firmware is built with it when
// FOXNODE_LIBSONDE_DIR points at SondeFox's native/libsonde (see
// firmware/CMakeLists.txt); without it every call here is a stub and the node
// is the plain rtl_tcp source it always was.
//
// Frequencies: the tracker listens on a list of up to TRACKER_MAX_FREQS
// frequencies. Those closer together than `span_hz` share one tune of the
// radio and are decoded at the same time, each by its own chain; the rest are
// visited in turn, `dwell_ms` each.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TRACKER_MAX_FREQS 8
#define TRACKER_MAX_CHAINS 6 // libsonde's limit per context (SONDE_MAX_SCAN_CHAINS)
#define TRACKER_MAX_SONDES 12

typedef struct {
    uint32_t version;
    uint8_t enabled;   // decode while no rtl_tcp client is connected
    uint8_t rs41;      // decoder families: Vaisala RS41 ...
    uint8_t others;    // ... and DFM, M10, M20
    uint8_t core;      // core the decoder task runs on (0: with the network, 1: with the radio)
    uint8_t n_freqs;
    uint8_t demod_96k; // 1: ~96 kS/s demodulator (libsonde's wide setting) instead of ~50 kS/s
    uint8_t dc_notch;  // 1: libsonde's in-channel DC notch (the LO normally sits off the sonde: 0)
    uint8_t repeat;    // test aid: decode freqs[0] on this many chains at once (0, 1: off)
    uint16_t dwell_ms; // per group of frequencies when there are several groups
    uint16_t pad;
    uint32_t bw_hz;    // channel filter, total width
    uint32_t span_hz;  // frequencies within this span share one tune
    uint32_t freqs[TRACKER_MAX_FREQS];
} tracker_config_t;

// Load the saved configuration and start the decoder task. ESP_ERR_NOT_SUPPORTED
// when the firmware was built without libsonde.
esp_err_t tracker_start(void);
bool tracker_built(void);

// ---- engine side (called from the engine task, core 1) ----

// The centre frequency the tracker wants the radio on right now, in the same
// sense as an rtl_tcp client's centre; 0: nothing to do (disabled, no
// frequencies, not built).
uint32_t tracker_wanted_centre(void);
// Raw IQ, `pairs` interleaved int16 I/Q, captured with the radio's LO at
// `lo_hz` (the wanted centre plus the front end's LO offset). Never blocks:
// what the decoder cannot take is dropped and counted.
void tracker_push_iq(const int16_t *iq, size_t pairs, double rate_hz, uint32_t lo_hz);
// A client took the radio (true) or gave it back (false).
void tracker_set_preempted(bool preempted);

// ---- configuration and status (any task) ----

void tracker_get_config(tracker_config_t *out);
// One "key=value" change on a copy; tracker_commit() validates, applies and
// saves. Keys: enabled, rs41, others, core, demod_96k, dc_notch, repeat,
// dwell_ms, bw_hz, span_hz, freqs (comma-separated Hz, or MHz with a decimal
// point). ESP_ERR_NOT_FOUND: unknown key; ESP_ERR_INVALID_ARG: bad value.
esp_err_t tracker_edit(tracker_config_t *cfg, const char *key, const char *value);
esp_err_t tracker_commit(const tracker_config_t *cfg);
// Forget the sondes heard and zero the counters.
void tracker_clear(void);
// Status as one JSON object; returns the length written (always terminated).
size_t tracker_json(char *out, size_t cap);

// ---- replay: decode a recording instead of the radio (test and benchmark) ----

#define TRACKER_REPLAY_CU8 0  // rtl_tcp's unsigned 8-bit I/Q
#define TRACKER_REPLAY_CS16 1 // little-endian int16 I/Q, the radio's own format

// Run `len` bytes of recorded IQ through the decoder `loops` times, with the
// configured frequencies and decoders, as if the radio's LO had been at
// lo_hz. `data` must come from heap_caps_malloc and belongs to the tracker
// from here on (also when this fails). realtime: paced like the radio would
// deliver it; otherwise as fast as the decoder goes, which measures how much
// signal one core can decode per second. The radio is ignored meanwhile; the
// result is in tracker_json() under "replay".
esp_err_t tracker_replay(void *data, size_t len, int fmt, uint32_t rate_hz, uint32_t lo_hz, unsigned loops,
                         bool realtime);
void tracker_replay_stop(void);

#ifdef __cplusplus
}
#endif
