// SPDX-License-Identifier: MIT OR Apache-2.0
//
// SondeHub upload: the sondes the tracker decodes (tracker.h) go to
// sondehub.org, the way the SondeFox apps send theirs.
//
// What is sent, and what is held back, is decided by SondeFox's own uploader
// library (libsonde_app: the gate, the plausibility check, the queue, the
// JSON and the station record), which is checked byte for byte against the
// phone apps. This module only wires it to the node: frames from the tracker
// in, HTTPS requests out, settings and status for the web page. Like
// libsonde, that library is not part of this repository: it is found beside
// libsonde (FOXNODE_LIBSONDE_DIR/../libsonde_app), and without it every call
// here is a stub.
//
// SondeHub has two services with two formats: radiosondes go to
// /sondes/telemetry, amateur balloon payloads (Horus Binary, RTTY) to
// /amateur/telemetry, never in one request. The amateur one is a switch of
// its own, under the master switch.
//
// Off by default. Nothing is sent without a callsign, without the node
// knowing the time (SNTP over the uplink, net.h), or from a recording.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t version;
    uint8_t upload;       // send telemetry (the master switch)
    uint8_t listener;     // also announce this station (callsign, position, radio, antenna)
    uint8_t gps;          // position and time from the board's GNSS (gnss.h) instead of lat/lon/alt
    uint8_t amateur;      // with `upload`: amateur balloon payloads too, to SondeHub's Amateur service
    uint32_t dest;        // which server the switches were set for (the firmware's: not a setting)
    uint32_t reserved;
    double lat, lon, alt; // the station's own position, typed in; NaN lat or lon: not given
    char callsign[32];
    char radio[48];
    char antenna[48];
    char email[64];       // contact for SondeHub's admins; empty: none
} sondehub_config_t;

// Load the saved settings and start the uploader task. Call after
// tracker_start(). ESP_ERR_NOT_SUPPORTED: built without the library.
esp_err_t sondehub_start(void);
bool sondehub_built(void);
bool sondehub_running(void); // started: settings can be read and changed

void sondehub_get_config(sondehub_config_t *out);
// One "key=value" change on a copy; sondehub_commit() validates, saves and
// applies. Keys: upload, listener, gps, amateur, callsign, radio, antenna,
// email, lat, lon, alt (an empty lat or lon removes the position).
// ESP_ERR_NOT_FOUND: unknown key; ESP_ERR_INVALID_ARG: bad value.
esp_err_t sondehub_edit(sondehub_config_t *cfg, const char *key, const char *value);
// ESP_ERR_INVALID_ARG: a value out of range. ESP_ERR_INVALID_STATE: upload or
// listener switched on without a valid callsign.
esp_err_t sondehub_commit(const sondehub_config_t *cfg);

// Settings, where it uploads to and as what, the queue, counters, the last
// answer and why frames were held back, as one JSON object. Returns the
// length written (always terminated).
size_t sondehub_json(char *out, size_t cap);
#define SONDEHUB_API_SONDES 0  // radiosondes: /sondes/telemetry
#define SONDEHUB_API_AMATEUR 1 // amateur payloads: /amateur/telemetry

// The JSON array of the last upload to one of the two services as it was
// before gzip, exactly what the server was sent. Returns its full length
// (which may exceed cap; at most cap - 1 bytes are copied, terminated).
// 0: nothing sent there yet.
size_t sondehub_last_batch(int api, char *out, size_t cap);

// A short copy of the state, for the display.
#define SONDEHUB_ST_OFF 0         // upload switched off
#define SONDEHUB_ST_NO_CALLSIGN 1
#define SONDEHUB_ST_NO_CLOCK 2    // waiting for the time
#define SONDEHUB_ST_NO_UPLINK 3   // no way to the server
#define SONDEHUB_ST_WAITING 4     // holding back after an error or a refusal
#define SONDEHUB_ST_READY 5       // uploading
#define SONDEHUB_ST_BLOCKED 6     // this build may not upload (no agreed name, not a release)

typedef struct {
    bool running;      // the uploader is in this firmware and started
    uint8_t state;     // SONDEHUB_ST_*
    uint32_t uploaded; // frames, both services
    uint32_t waiting;  // frames queued
} sondehub_status_t;

void sondehub_status(sondehub_status_t *out);

// Try the way to the upload server: connect, complete the TLS handshake
// (the server's certificate is checked), disconnect. No request is made and
// no data is sent. The result appears in sondehub_json() under "link_test".
// Works in every build, also one that may not upload.
esp_err_t sondehub_link_test(void);

// Builds for a stand-in server only (FOXNODE_SONDEHUB_MOCK): set the node's
// clock by hand, there being no SNTP on a bench. ESP_ERR_NOT_SUPPORTED in
// every other build.
esp_err_t sondehub_test_clock(int64_t utc_ms);

// Builds for a stand-in server only: check this build of the uploader
// against SondeFox's golden vectors (sondehub_selftest.cpp). `tsv` is one of
// its vector files, uncompressed; the result is a JSON object in `report`.
// ESP_ERR_NOT_SUPPORTED in every other build.
esp_err_t sondehub_selftest(char *tsv, size_t len, char *report, size_t cap);

#ifdef __cplusplus
}
#endif
