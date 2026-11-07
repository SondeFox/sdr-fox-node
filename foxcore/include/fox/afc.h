// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Front-end-independent helpers that sit beside the resynthesizer:
//
// * Duty-cycle AFC. A hard-decision FM slicer with its threshold at the LO
//   frequency spends more time "high" when the carrier sits above the LO.
//   Radiosonde payloads are DC-balanced (Manchester, or whitened like the
//   RS41), so over a few hundred milliseconds the duty cycle should be 50%.
//   The error drives the LO: no FEI register or chip-specific AFC needed,
//   which is what lets the same loop serve SX127x, LR20xx and others.
//
// * RSSI noise-floor tracker and the RSSI -> synthetic amplitude map.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float gain;           // fraction of the deviation applied per update
    float deadband;       // ignore |duty - 0.5| below this
    int32_t max_hz;       // clamp on the total correction
    int32_t correction_hz;
    float last_duty;
} fox_afc_t;

void fox_afc_init(fox_afc_t *afc, float gain, float deadband, int32_t max_hz);
// Feed one duty measurement taken while a signal was present. Returns true if
// the correction changed (caller retunes the front end to LO + correction).
bool fox_afc_update(fox_afc_t *afc, float duty, uint32_t deviation_hz);
void fox_afc_reset(fox_afc_t *afc);

typedef struct {
    float floor_dbm;      // tracked noise floor
    float rssi_dbm;       // smoothed RSSI
    float rise_db_per_s;  // how fast the floor may creep up
    bool primed;
} fox_snr_t;

void fox_snr_init(fox_snr_t *t, float rise_db_per_s);
// Feed an RSSI reading taken `dt_s` after the previous one; returns SNR in dB.
float fox_snr_update(fox_snr_t *t, float rssi_dbm, float dt_s);
// Re-seed after retuning (the floor differs per channel/gain).
void fox_snr_reset(fox_snr_t *t);

// SNR (dB) -> carrier amplitude in LSB for the synthesizer. Keeps a floor so a
// weak-but-decodable signal is not buried under the synthetic noise.
uint8_t fox_amplitude_for_snr(float snr_db, uint8_t min_amp, uint8_t max_amp);

#ifdef __cplusplus
}
#endif
