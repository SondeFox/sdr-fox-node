// SPDX-License-Identifier: MIT OR Apache-2.0
//
// The board's GNSS receiver, where it has a connection for one (board.h:
// BOARD_HAS_GNSS; the Meshnology W12's L76K header). It gives the SondeHub
// uploader (sondehub.h) the station's own position and, without an uplink
// time server, the time.
//
// Off unless asked for: a running GNSS module is one more source of spurs
// next to the radio. NMEA is parsed by SondeFox's app library (libsonde_app),
// so like the uploader this is a stub without it, and on boards with no GNSS.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool built;    // this board has a GNSS connection and the firmware reads it
    bool enabled;  // powered and listened to
    bool seen;     // sentences arrived in the last 5 s: a module is fitted and talking
    bool valid;    // it has a position fix now
    double lat, lon; // degrees; the last valid ones
    double alt_msl;  // metres above mean sea level; NaN: not given
    int sats;        // satellites used
    float hdop;      // NaN: not given
    int64_t fix_age_ms; // since the last valid position; -1: never
    int64_t utc_ms;     // the receiver's UTC at its last sentence with a date; 0: none yet
    uint32_t sentences, checksum_errors;
} gnss_status_t;

// Start the reader (powered down until gnss_set_enabled(true)).
// ESP_ERR_NOT_SUPPORTED: no GNSS on this board, or built without libsonde_app.
esp_err_t gnss_start(void);
bool gnss_built(void);
void gnss_set_enabled(bool on);
void gnss_status(gnss_status_t *out);
// The latest valid position and its age. False: no fix yet, or disabled.
bool gnss_fix(double *lat, double *lon, double *alt_msl, int64_t *age_ms);

#ifdef __cplusplus
}
#endif
