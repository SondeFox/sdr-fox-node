// SPDX-License-Identifier: MIT OR Apache-2.0
//
// On-device UI state machine (plain C, host-testable, no clock: every call
// carries now_ms). The firmware feeds it button events and a status model
// every 500 ms; it emits effects (ui_fx_t) for the firmware to run.
// Specification: docs/UI.md.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ui_button.h"

typedef enum {
    UI_PG_HOME,
    UI_PG_WIFI,
    UI_PG_QR,
    UI_PG_USB,
    UI_PG_RADIO,
    UI_PG_NODE,
    UI_PG_TRACKER, // only while m.has_tracker; last, so the tap counts to the others never change
    UI_PG_COUNT
} ui_page_t;
typedef enum { UI_LINK_NONE = 0, UI_LINK_WIFI = 1, UI_LINK_USB = 2 } ui_link_t;

// The TRACKER page: decoding on the node, its upload, and the GPS or clock.
typedef enum { UI_TRK_OFF, UI_TRK_IDLE, UI_TRK_CLIENT, UI_TRK_DECODING, UI_TRK_REPLAY } ui_trk_t;
typedef enum {
    UI_UP_NONE,
    UI_UP_OFF,
    UI_UP_NO_CALLSIGN,
    UI_UP_NO_CLOCK,
    UI_UP_NO_UPLINK,
    UI_UP_WAITING,
    UI_UP_READY,
    UI_UP_BLOCKED
} ui_up_t;
typedef enum { UI_GPS_NONE, UI_GPS_OFF, UI_GPS_NO_MODULE, UI_GPS_SEARCH, UI_GPS_FIX } ui_gps_t;
typedef enum { UI_CLK_NONE, UI_CLK_SERVER, UI_CLK_GPS, UI_CLK_HAND } ui_clk_t;

typedef struct { // rebuilt by the firmware every 500 ms
    // capabilities (fixed per boot)
    bool has_usb_otg, has_battery;
    uint8_t fe_choices[4], n_fe; // frontend_id_t values this board offers, in menu order
    const char *board, *fw, *default_pass;
    // saved settings, and the restart-class values this boot runs with
    uint8_t ap_enabled, ap_channel, usb_mode, frontend, listen_mode, screen_off;
    uint8_t boot_usb_mode, boot_frontend;
    char ssid[33], pass[65];
    // live: Wi-Fi
    bool ap_up, ap_forced;
    uint8_t stations;
    // live: USB
    bool usb_net_running, usb_host, usb_suspended, usb_serial_once, usb_failed;
    const char *usb_kind; // "ncm" / "ecm"
    uint32_t usb_rx, usb_tx, usb_tx_drops, usb_tx_retries;
    // live: client
    bool client;
    ui_link_t client_link;
    char peer[24];
    float mbit_s;
    // live: radio
    const char *fe_label; // "LR2021 raw IQ", "SX1276 resynth", ...
    const char *chip;     // "LR2021" / "SX1276" / "SX1272"
    bool fe_ok, native_iq, testgen;
    uint32_t center_hz, listen_hz, rate_hz;
    uint32_t max_rate_hz; // highest client rate the front end and link can feed
    bool rate_too_high;   // the client asked for more: its stream has gaps
    uint32_t fe_min_hz, fe_max_hz; // the radio's tunable range (0, 0: not reported)
    bool freq_out_of_range;        // the radio is parked outside it: noise only
    double in_rate;
    float level, floor, snr_db;
    int32_t afc_hz;
    float duty;
    const char *profile, *mode;
    uint32_t fifo_losses, fifo_errors, edge_overflows, edges_per_s, blocks_dropped;
    uint8_t gain_step;
    float cpu_load;
    // node
    int bat_mv; // < 0: no reading
    bool bat_cal;
    bool bat_charging; // from a charger that says so (T-Beam PMU); else inferred from > 4.2 V
    uint32_t uptime_s, heap_free, psram_free;
    const char *reset; // "power", "sw", "panic", "wdt", "brown", "deep", "other"
    // tracker: decoding on the node (the TRACKER page)
    bool has_tracker;      // this firmware decodes on this board (fixed per boot)
    uint8_t trk_state;     // ui_trk_t
    uint8_t trk_n_freqs;   // frequencies in its list
    uint8_t trk_load_pct;  // decoder task, percent of its core
    bool trk_overload;     // input is being dropped: more to decode than the core carries
    bool trk_sonde;        // a sonde was heard: its serial, type, altitude and age are valid
    uint32_t trk_freq_hz;  // the frequency (the first of the tune it is on)
    uint32_t trk_frames;   // frames decoded
    char trk_serial[16];   // the sonde heard last; may be empty (no serial yet)
    const char *trk_type;  // "RS41", "DFM", "Horus v2", ...: static text
    int32_t trk_alt_m;     // INT32_MIN: no altitude
    uint32_t trk_age_s;    // seconds since it was heard
    // ... its upload to SondeHub
    uint8_t up_state;      // ui_up_t (UI_UP_NONE: not in this firmware)
    uint16_t up_wait;      // frames waiting
    uint32_t up_sent;      // frames uploaded
    // ... and the GPS, or without one the clock
    uint8_t gps_state;     // ui_gps_t (UI_GPS_NONE: no GPS on this board)
    uint8_t gps_sats;
    uint8_t clock_src;     // ui_clk_t
} ui_model_t;

typedef enum {
    UI_FX_NONE = 0,
    UI_FX_SET_AP,        // arg 0/1
    UI_FX_SET_CHANNEL,   // arg channel
    UI_FX_SET_PASS,      // pass
    UI_FX_SET_SCREEN,    // arg screen_off (x 10 s, 0 = never)
    UI_FX_SET_USB_MODE,  // arg usb_mode_t
    UI_FX_SET_FRONTEND,  // arg frontend_id_t
    UI_FX_RESCAN,
    UI_FX_RESTART,
    UI_FX_SERIAL_ONCE,
    UI_FX_RECOVER_LINKS,
} ui_fx_kind_t;

typedef struct {
    ui_fx_kind_t kind;
    int32_t arg;
    char pass[13];
} ui_fx_t;

// Read-only view of the state for /api/ui and the tests.
typedef struct {
    const char *state;  // "boot", "off", "page", "menu", "edit", "confirm", "newpass",
                        // "restart_prompt", "recovery", "applying", "note", "restarting"
    const char *page;   // "home", "wifi", "qr", "usb", "radio", "node", "tracker"
    const char *origin; // page a menu/edit/confirm was opened from
    const char *menu;   // "wifi", "usb", "radio", "node" or NULL
    int cursor;         // menu/confirm cursor, -1 if none
    const char *items[6];
    int n_items;
    const char *edit_kind; // "channel", "usb_mode", "frontend", "screen" or NULL
    int edit_value;
    bool screen_on, dimmed;
    uint8_t shift;
    uint32_t pending_restart; // SETTINGS_PENDING_* from the model
} ui_info_t;

// The context. Its fields are private to ui.c and ui_view.c.
typedef struct ui ui_t;
#include "ui_private.h"

void ui_init(ui_t *u, uint32_t (*rand32)(void), uint32_t now_ms);
void ui_set_model(ui_t *u, const ui_model_t *m, uint32_t now_ms);
void ui_event(ui_t *u, ui_btn_event_t ev, uint32_t now_ms);
void ui_tick(ui_t *u, uint32_t now_ms);
// True once per effect; at most one effect is outstanding.
bool ui_take_fx(ui_t *u, ui_fx_t *fx);
void ui_fx_done(ui_t *u, bool ok, const char *err, uint32_t now_ms);
// Test API: PAGE(HOME), screen on, timers restarted, swallow cleared.
void ui_test_home(ui_t *u, uint32_t now_ms);

bool ui_screen_on(const ui_t *u);
bool ui_dimmed(const ui_t *u);
uint8_t ui_shift(const ui_t *u); // pixel shift 0..2 for burn-in
const char *ui_state_name(const ui_t *u); // "page:wifi", "menu:usb", "edit:channel", ...
void ui_get_info(const ui_t *u, ui_info_t *out);
