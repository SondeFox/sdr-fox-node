// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Tracker mode, built without libsonde (tracker.h): the node is an rtl_tcp
// source only.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tracker.h"

bool tracker_built(void) { return false; }
bool tracker_has_afsk(void) { return false; }
bool tracker_has_amateur(void) { return false; }
esp_err_t tracker_start(void) { return ESP_ERR_NOT_SUPPORTED; }
uint32_t tracker_wanted_centre(void) { return 0; }
void tracker_push_iq(const int16_t *iq, size_t pairs, double rate_hz, uint32_t lo_hz)
{
    (void)iq;
    (void)pairs;
    (void)rate_hz;
    (void)lo_hz;
}
void tracker_set_preempted(bool preempted) { (void)preempted; }
void tracker_set_frame_sink(tracker_frame_sink_t sink, void *user)
{
    (void)sink;
    (void)user;
}
void tracker_get_config(tracker_config_t *out) { memset(out, 0, sizeof(*out)); }
esp_err_t tracker_edit(tracker_config_t *cfg, const char *key, const char *value)
{
    (void)cfg;
    (void)key;
    (void)value;
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t tracker_commit(const tracker_config_t *cfg)
{
    (void)cfg;
    return ESP_ERR_NOT_SUPPORTED;
}
void tracker_clear(void) {}
void tracker_status(tracker_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = "";
}
esp_err_t tracker_set_horus_ids(const char *text, size_t len)
{
    (void)text;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
}
size_t tracker_json(char *out, size_t cap)
{
    const int n = snprintf(out, cap, "{\"built\":false}");
    return n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap - 1;
}
esp_err_t tracker_replay(void *data, size_t len, int fmt, uint32_t rate_hz, uint32_t lo_hz, unsigned loops,
                         bool realtime)
{
    (void)len;
    (void)fmt;
    (void)rate_hz;
    (void)lo_hz;
    (void)loops;
    (void)realtime;
    free(data);
    return ESP_ERR_NOT_SUPPORTED;
}
void tracker_replay_stop(void) {}
size_t tracker_replay_reserve(void) { return 0; }
