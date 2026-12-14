// SPDX-License-Identifier: Apache-2.0
//
// The SondeHub record: the telemetry entries this node would upload, kept in
// flash one file per sonde, so they can be handed to SondeHub when they check
// a new uploader's output (docs/SONDEHUB.md, "Recording entries").
//
// The entries come from a second copy of the uploader library's queue, fed
// the same frames as the real one and flushed on the same 15 s cadence, but
// with upload taken as switched on: the same gate, duplicate filter and
// send-time checks decide what is in a bundle, and the library writes it. A
// bundle is then split into its entries, and each entry goes to its sonde's
// record. Nothing is sent anywhere: this works with upload off and in a build
// that may not upload at all.
//
// Entries are staged in PSRAM and written to flash in batches (every
// `save_s` seconds, when a sonde has gone quiet, when a stage fills, or on
// request): every flash write stops both cores for a moment, which the
// LR2021 reader can feel.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// GET /api/sondehub/record: settings, storage, counters and the list of
// sondes recorded. Returns the length written (0: not built in).
size_t sondehub_record_json(char *out, size_t cap);

// POST /api/sondehub/record: one setting or action. Keys: enabled (0/1),
// max_kb (per sonde), save_s (flash write interval), save (1: write staged
// entries now), clear (1: delete everything), delete (a sonde's key).
// ESP_ERR_INVALID_ARG: bad key or value; ESP_ERR_NOT_SUPPORTED: not built in.
esp_err_t sondehub_record_set(const char *key, const char *value);

// One sonde's record as a JSON array of entries, in a buffer from PSRAM that
// the caller frees with heap_caps_free(). ESP_ERR_NOT_FOUND: no such sonde.
esp_err_t sondehub_record_export(const char *key, char **out, size_t *len);

#ifdef __cplusplus
}

#include "sonde_app/sondehub.h"
#include "sonde_app/sondehub_queue.h"

namespace foxnode_record {

namespace sh = sonde_app::sondehub;

// From sondehub_start(): the identity entries carry (the build's name, or a
// placeholder when it has none) and the uploader's queue settings.
esp_err_t init(const sh::Identity &id, bool id_placeholder, const sh::QueueConfig &qc, int core);
// From the uploader task, for every frame it is handed (before its own
// choices about amateur payloads).
void offer(const sh::Station &st, const sh::Frame &f, int64_t now_ms);
// From the uploader task at every step: the 15 s flush of the record's queue.
void tick(const sh::Station &st, const sh::ReceiverFix *fix, int64_t now_ms);

} // namespace foxnode_record
#endif
