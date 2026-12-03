// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Model fixtures and drivers for the on-device UI tests (docs/UI.md §5.8 and
// §15.3). Every golden screen is reached through the real state machine:
// a fixture model, then the gestures a user would make.
#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "settings_types.h"
#include "ui.h"
#include "ui_button.h"
#include "ui_view.h"
#include "ui_wifi.h"

// Not every test uses every fixture.
#if defined(__GNUC__)
#define FX_UNUSED __attribute__((unused))
#else
#define FX_UNUSED
#endif

// ---------------------------------------------------------------- RNG

// The first 12 draws give the generated-password fixture "k7mqx3vd9tfa";
// later draws come from an LCG, so every NEWPASS entry is fresh.
static const uint32_t FX_PASS_DRAWS[12] = {9, 28, 10, 13, 20, 24, 18, 3, 30, 16, 5, 0};
static unsigned fx_rand_i;
static uint32_t fx_lcg = 12345u;

static void fx_rand_reset(void)
{
    fx_rand_i = 0;
    fx_lcg = 12345u;
}

static uint32_t fx_rand32(void)
{
    if (fx_rand_i < 12) {
        return FX_PASS_DRAWS[fx_rand_i++] + 31u * 1000u;
    }
    fx_lcg = fx_lcg * 1664525u + 1013904223u;
    return fx_lcg;
}

// ---------------------------------------------------------------- models

#define FX_SSID "SDRFOX-1A2B"
#define FX_GEN_PASS "k7mqx3vd9tfa"

// §5.8 fixture: AP up with 1 phone, USB network device with a host, a client
// on USB at 4.00 Mbit/s, LR2021 at 403 MHz, battery 79 %.
static ui_model_t fx_base(void)
{
    ui_model_t m;
    memset(&m, 0, sizeof(m));
    m.has_usb_otg = true;
    m.has_battery = true;
    m.fe_choices[0] = FRONTEND_LR2021;
    m.fe_choices[1] = FRONTEND_TESTGEN_IQ;
    m.fe_choices[2] = FRONTEND_TESTGEN_EDGES;
    m.n_fe = 3;
    m.board = "Meshnology W12";
    m.fw = "0.1.0";
    m.default_pass = "sondefox";
    m.ap_enabled = 1;
    m.ap_channel = 6;
    m.usb_mode = USB_MODE_NETWORK;
    m.frontend = FRONTEND_LR2021;
    m.listen_mode = LISTEN_FOLLOW;
    m.screen_off = 6;
    m.boot_usb_mode = USB_MODE_NETWORK;
    m.boot_frontend = FRONTEND_LR2021;
    snprintf(m.ssid, sizeof(m.ssid), "%s", FX_SSID);
    snprintf(m.pass, sizeof(m.pass), "%s", "sondefox");
    m.ap_up = true;
    m.stations = 1;
    m.usb_net_running = true;
    m.usb_host = true;
    m.usb_kind = "ncm";
    m.usb_rx = 1204;
    m.usb_tx = 98211;
    m.usb_tx_drops = 0;
    m.usb_tx_retries = 3;
    m.client = true;
    m.client_link = UI_LINK_USB;
    snprintf(m.peer, sizeof(m.peer), "%s", "192.168.7.2");
    m.mbit_s = 4.0f;
    m.fe_label = "LR2021 raw IQ";
    m.chip = "LR2021";
    m.fe_ok = true;
    m.native_iq = true;
    m.center_hz = 403000000u;
    m.listen_hz = 403000000u;
    m.rate_hz = 250000u;
    m.in_rate = 250012.0;
    m.level = -61.0f;
    m.floor = -100.0f;
    m.snr_db = 18.4f;
    m.profile = "RS41";
    m.mode = "follow";
    m.gain_step = 12;
    m.cpu_load = 0.41f;
    m.bat_mv = 3980;
    m.bat_cal = true;
    m.uptime_s = 86400u + 2u * 3600u + 13u * 60u;
    m.heap_free = 212u * 1024u;
    m.psram_free = 7969177u; // 7.6 MiB
    m.reset = "sw";
    return m;
}

static void fx_no_client(ui_model_t *m)
{
    m->client = false;
    m->client_link = UI_LINK_NONE;
    m->peer[0] = '\0';
    m->mbit_s = 0;
}

static void fx_ap_off(ui_model_t *m)
{
    m->ap_enabled = 0;
    m->ap_up = false;
    m->ap_forced = false;
    m->stations = 0;
}

// USB is a serial console this boot (the setting); the AP is forced on.
static void fx_usb_serial(ui_model_t *m)
{
    m->usb_mode = USB_MODE_SERIAL;
    m->boot_usb_mode = USB_MODE_SERIAL;
    m->usb_net_running = false;
    m->usb_host = false;
    m->ap_forced = true;
    fx_no_client(m);
}

static void fx_sx(ui_model_t *m)
{
    m->fe_choices[0] = FRONTEND_SX127X;
    m->fe_choices[1] = FRONTEND_TESTGEN_EDGES;
    m->fe_choices[2] = FRONTEND_TESTGEN_IQ;
    m->n_fe = 3;
    m->frontend = FRONTEND_SX127X;
    m->boot_frontend = FRONTEND_SX127X;
    m->fe_label = "SX1276 resynth";
    m->chip = "SX1276";
    m->native_iq = false;
    m->listen_hz = 403001200u;
    m->mode = "follow";
    m->level = -98.0f;
    m->floor = -112.0f;
    m->snr_db = 14.0f;
    m->afc_hz = 1240;
    m->duty = 0.5f;
    m->edges_per_s = 4800;
    m->edge_overflows = 0;
}

// The node decodes by itself (§6.8): one RS41 on 404 MHz, heard 3 s ago, its
// frames uploaded, a GPS fix. No SDR client: one would pause the decoder.
static void fx_tracker(ui_model_t *m)
{
    fx_no_client(m);
    m->has_tracker = true;
    m->trk_state = UI_TRK_DECODING;
    m->trk_n_freqs = 1;
    m->trk_load_pct = 35;
    m->trk_freq_hz = 404000000u;
    m->trk_frames = 1234;
    m->trk_sonde = true;
    snprintf(m->trk_serial, sizeof(m->trk_serial), "%s", "X1234567");
    m->trk_type = "RS41";
    m->trk_alt_m = 12345;
    m->trk_age_s = 3;
    m->up_state = UI_UP_READY;
    m->up_wait = 2;
    m->up_sent = 120;
    m->gps_state = UI_GPS_FIX;
    m->gps_sats = 7;
    m->clock_src = UI_CLK_GPS;
}

// Taps from HOME to TRACKER, the last page, with the §5.8 fixture (AP up, OTG).
#define FX_TAPS_TRACKER 6

// ---------------------------------------------------------------- driving

static uint32_t fx_now;
// Where fx_start() puts the clock: 0, or just below the uint32 millisecond
// wrap (test_ui runs its scenarios a second time from there).
static uint32_t fx_t0;

static uint32_t fx_hold_ms(ui_btn_event_t ev)
{
    switch (ev) {
    case UI_BTN_SHORT:
        return 150;
    case UI_BTN_TOO_SHORT:
        return 650;
    case UI_BTN_LONG:
        return 1200;
    case UI_BTN_CANCEL:
        return 6000;
    case UI_BTN_VLONG:
        return 12000;
    default:
        return 0;
    }
}

// Boot with model m at fx_t0 and let BOOT end (1 s with a model).
static void fx_start(ui_t *u, const ui_model_t *m)
{
    fx_rand_reset();
    fx_now = fx_t0;
    ui_init(u, fx_rand32, fx_now);
    ui_set_model(u, m, fx_now);
    fx_now = fx_t0 + 1000u;
    ui_tick(u, fx_now);
}

// One gesture: DOWN, the hold, then the classified release.
static void fx_ev(ui_t *u, ui_btn_event_t ev)
{
    ui_event(u, UI_BTN_DOWN, fx_now);
    fx_now += fx_hold_ms(ev);
    ui_event(u, ev, fx_now);
    fx_now += 20;
    ui_tick(u, fx_now);
}

static void fx_taps(ui_t *u, int n)
{
    for (int i = 0; i < n; ++i) {
        fx_ev(u, UI_BTN_SHORT);
    }
}

// The firmware's side of an effect: take it, report the result.
static bool fx_run(ui_t *u, bool ok, ui_fx_t *out)
{
    ui_fx_t fx;
    if (!ui_take_fx(u, &fx)) {
        return false;
    }
    if (out) {
        *out = fx;
    }
    fx_now += 50;
    ui_fx_done(u, ok, ok ? NULL : "ESP_FAIL", fx_now);
    return true;
}

static ui_hold_t fx_no_hold(void)
{
    ui_hold_t h = {UI_HOLD_NONE, 0, 0, 0};
    return h;
}

// The hold the real classifier reports held_ms into a press.
static ui_hold_t fx_hold_at(uint32_t held_ms)
{
    ui_btn_t b;
    ui_btn_init(&b, false, 0);
    uint32_t t = 0;
    for (; t < 100; t += 10) {
        ui_btn_feed(&b, false, t);
    }
    const uint32_t t0 = t;
    for (; t <= t0 + held_ms; t += 10) {
        ui_btn_feed(&b, true, t);
    }
    return ui_btn_hold(&b, t0 + held_ms);
}

// ---------------------------------------------------------------- goldens

typedef struct {
    const char *name;
    void (*setup)(ui_t *u, ui_hold_t *hold);
    int row; // -1: full screen; 0 or 1: single-row golden (that row only)
} fx_golden_t;

#define G(n) static void g_##n(ui_t *u, ui_hold_t *hold)

// What the panel shows from ui_start() on: the firmware passes the board and
// version with ui_set_identity(); the first model comes later.
G(boot)
{
    fx_rand_reset();
    fx_now = 0;
    ui_init(u, fx_rand32, 0);
    ui_set_identity(u, "Meshnology W12", "0.1.0");
    fx_now = 400;
    ui_tick(u, fx_now);
    (void)hold;
}

G(home_streaming)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    (void)hold;
}

G(home_ready)
{
    ui_model_t m = fx_base();
    fx_no_client(&m);
    m.stations = 0;
    m.usb_host = false;
    fx_start(u, &m);
    (void)hold;
}

G(home_nolink)
{
    ui_model_t m = fx_base();
    fx_no_client(&m);
    fx_ap_off(&m);
    m.usb_host = false;
    fx_start(u, &m);
    (void)hold;
}

G(home_noradio)
{
    ui_model_t m = fx_base();
    fx_no_client(&m);
    m.stations = 0;
    m.fe_ok = false;
    fx_start(u, &m);
    (void)hold;
}

G(home_testsig)
{
    ui_model_t m = fx_base();
    m.testgen = true;
    m.frontend = FRONTEND_TESTGEN_IQ;
    m.boot_frontend = FRONTEND_TESTGEN_IQ;
    m.fe_label = "test IQ";
    fx_start(u, &m);
    (void)hold;
}

G(home_lowbat)
{
    ui_model_t m = fx_base();
    m.bat_mv = 3324; // 12 %
    fx_start(u, &m);
    (void)hold;
}

// A charger that reports its state (T-Beam PMU): "chg" below 4.2 V, and a
// low cell on charge is not shown as a warning.
G(home_pmu_charging)
{
    ui_model_t m = fx_base();
    m.bat_mv = 4087;
    m.bat_charging = true;
    fx_start(u, &m);
    (void)hold;
}

G(home_lowbat_charging)
{
    ui_model_t m = fx_base();
    m.bat_mv = 3324; // 12 %, on charge
    m.bat_charging = true;
    fx_start(u, &m);
    (void)hold;
}

G(node_pmu_charging)
{
    ui_model_t m = fx_base();
    m.bat_mv = 4087;
    m.bat_charging = true;
    fx_start(u, &m);
    fx_taps(u, 5);
    (void)hold;
}

G(wifi_default)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 1);
    (void)hold;
}

G(wifi_generated)
{
    ui_model_t m = fx_base();
    snprintf(m.pass, sizeof(m.pass), "%s", FX_GEN_PASS);
    fx_start(u, &m);
    fx_taps(u, 1);
    (void)hold;
}

G(wifi_long)
{
    ui_model_t m = fx_base();
    snprintf(m.ssid, sizeof(m.ssid), "%s", "My-Fox-Node");
    snprintf(m.pass, sizeof(m.pass), "%s", "correct-horse-battery-staple-41");
    m.ap_channel = 11;
    fx_start(u, &m);
    fx_taps(u, 1);
    (void)hold;
}

G(wifi_forced)
{
    ui_model_t m = fx_base();
    fx_usb_serial(&m);
    m.ap_enabled = 0;
    fx_start(u, &m);
    fx_taps(u, 1);
    (void)hold;
}

G(wifi_off)
{
    ui_model_t m = fx_base();
    fx_ap_off(&m);
    fx_start(u, &m);
    fx_taps(u, 1);
    (void)hold;
}

G(qr_default)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 2);
    (void)hold;
}

G(qr_generated)
{
    ui_model_t m = fx_base();
    snprintf(m.pass, sizeof(m.pass), "%s", FX_GEN_PASS);
    fx_start(u, &m);
    fx_taps(u, 2);
    (void)hold;
}

G(usb_net)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 3);
    (void)hold;
}

G(usb_serial)
{
    ui_model_t m = fx_base();
    fx_usb_serial(&m);
    fx_start(u, &m);
    fx_taps(u, 3);
    (void)hold;
}

G(usb_serial_once)
{
    ui_model_t m = fx_base();
    fx_no_client(&m);
    m.usb_serial_once = true;
    m.usb_net_running = false;
    m.usb_host = false;
    m.ap_forced = true;
    fx_start(u, &m); // the one-boot serial boot starts on USB
    (void)hold;
}

G(usb_failed)
{
    ui_model_t m = fx_base();
    fx_no_client(&m);
    m.usb_failed = true;
    m.usb_net_running = false;
    m.usb_host = false;
    m.ap_forced = true;
    fx_start(u, &m);
    fx_taps(u, 3);
    (void)hold;
}

G(radio_lr2021)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 4);
    (void)hold;
}

G(radio_sx)
{
    ui_model_t m = fx_base();
    fx_sx(&m);
    fx_start(u, &m);
    fx_taps(u, 4);
    (void)hold;
}

G(node)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 5);
    (void)hold;
}

G(menu_wifi)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(menu_wifi_apoff)
{
    ui_model_t m = fx_base();
    fx_ap_off(&m);
    fx_start(u, &m);
    fx_taps(u, 1); // no QR page while the AP is down
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(menu_usb)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 3);
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(menu_radio)
{
    ui_model_t m = fx_base();
    m.listen_mode = LISTEN_SCAN;
    m.mode = "scan";
    fx_start(u, &m);
    fx_taps(u, 4);
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(menu_node)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 5);
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(edit_channel)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 2); // cursor on Channel
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1); // 6 -> 11
    (void)hold;
}

G(edit_usb)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 3);
    fx_ev(u, UI_BTN_LONG);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1); // network -> serial
    (void)hold;
}

G(edit_fe)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 4);
    fx_ev(u, UI_BTN_LONG);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1); // LR2021 -> TEST IQ
    (void)hold;
}

G(edit_screen)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 5);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1); // cursor on Screen off
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1); // 60 s -> 5 min
    (void)hold;
}

G(confirm_wifi_off)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1); // cursor on Wi-Fi AP
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(newpass)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(confirm_serial)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 3);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(confirm_restart)
{
    ui_model_t m = fx_base();
    m.usb_mode = USB_MODE_SERIAL; // saved from the web, waits for a restart
    fx_start(u, &m);
    fx_taps(u, 5);
    fx_ev(u, UI_BTN_LONG);
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(restart_prompt)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 3);
    fx_ev(u, UI_BTN_LONG);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG); // SET_USB_MODE(serial)
    fx_run(u, true, NULL);
    (void)hold;
}

G(recovery)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_ev(u, UI_BTN_VLONG);
    (void)hold;
}

G(note_cant_wifi_off)
{
    ui_model_t m = fx_base();
    fx_usb_serial(&m); // saved serial, AP enabled
    fx_start(u, &m);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    (void)hold;
}

G(applying)
{
    ui_model_t m = fx_base();
    fx_ap_off(&m);
    fx_start(u, &m);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG); // cursor on Wi-Fi AP (off)
    fx_ev(u, UI_BTN_LONG); // SET_AP(1)
    (void)hold;
}

G(toast_wifi_off)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG); // SET_AP(0)
    fx_run(u, true, NULL);
    (void)hold;
}

G(restarting)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 5);
    fx_ev(u, UI_BTN_LONG);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG); // RESTART
    (void)hold;
}

G(restarting_serial)
{
    ui_model_t m = fx_base();
    fx_start(u, &m);
    fx_taps(u, 3);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG);
    fx_taps(u, 1);
    fx_ev(u, UI_BTN_LONG); // SERIAL_ONCE
    (void)hold;
}

// Row-1 overlays on the WI-FI page (§7.9 "Hold-feedback and event-line rows").
G(row1_bar)
{
    g_wifi_default(u, hold);
    *hold = fx_hold_at(693); // permille 643: 9 of 14 cells
}

G(row1_long)
{
    g_wifi_default(u, hold);
    *hold = fx_hold_at(1200);
}

G(row1_too_short)
{
    g_wifi_default(u, hold);
    fx_ev(u, UI_BTN_TOO_SHORT);
}

G(row1_cancel)
{
    g_wifi_default(u, hold);
    *hold = fx_hold_at(4000);
}

G(row1_vlong)
{
    g_wifi_default(u, hold);
    *hold = fx_hold_at(12000);
}

G(row1_stuck)
{
    g_wifi_default(u, hold);
    *hold = fx_hold_at(21000);
}

G(row1_cancelled)
{
    g_wifi_default(u, hold);
    fx_ev(u, UI_BTN_CANCEL);
}

G(row1_client)
{
    ui_model_t m = fx_base();
    fx_no_client(&m);
    fx_start(u, &m);
    fx_taps(u, 1);
    m.client = true;
    m.client_link = UI_LINK_USB;
    snprintf(m.peer, sizeof(m.peer), "%s", "192.168.7.2");
    fx_now += 500;
    ui_set_model(u, &m, fx_now);
    (void)hold;
}

// Not a mockup of its own: HOME row 4 for a Wi-Fi client whose row would be
// 23 characters with the parentheses (§6.2), so they are dropped.
// A client (SDR++ by default) asked for 2.4 MS/s from a 250 kS/s front end.
G(home_rate_high)
{
    ui_model_t m = fx_base();
    m.rate_hz = 2400000;
    m.max_rate_hz = 250000;
    m.rate_too_high = true;
    fx_start(u, &m);
    (void)hold;
}

G(radio_rate_high)
{
    ui_model_t m = fx_base();
    m.rate_hz = 2400000;
    m.max_rate_hz = 250000;
    m.rate_too_high = true;
    fx_start(u, &m);
    fx_taps(u, 4);
    (void)hold;
}

// An SX1272 (860-1020 MHz only) while the client sits on a 403 MHz sonde.
static void fx_sx1272_403(ui_model_t *m)
{
    fx_sx(m);
    m->fe_label = "SX1272 resynth";
    m->chip = "SX1272";
    m->fe_min_hz = 860000000u;
    m->fe_max_hz = 1020000000u;
    m->freq_out_of_range = true;
}

G(home_freq_range)
{
    ui_model_t m = fx_base();
    fx_sx1272_403(&m);
    fx_start(u, &m);
    (void)hold;
}

G(radio_freq_range)
{
    ui_model_t m = fx_base();
    fx_sx1272_403(&m);
    fx_start(u, &m);
    fx_taps(u, 4);
    (void)hold;
}

G(home_wifi_peer)
{
    ui_model_t m = fx_base();
    m.client_link = UI_LINK_WIFI;
    snprintf(m.peer, sizeof(m.peer), "%s", "192.168.4.100");
    fx_start(u, &m);
    (void)hold;
}

// JOIN QR after a release in the dead zone: the WI-FI page carries the event
// line for 1.5 s (§4.4), then the QR comes back.
G(joinqr_too_short)
{
    g_qr_default(u, hold);
    fx_ev(u, UI_BTN_TOO_SHORT);
}

// TRACKER (§6.8). Off: the node is a plain SDR, its client streams; whatever
// was decoded before is not shown.
G(tracker_off)
{
    ui_model_t m = fx_base();
    fx_tracker(&m);
    m.client = true;
    m.client_link = UI_LINK_USB;
    snprintf(m.peer, sizeof(m.peer), "%s", "192.168.7.2");
    m.trk_state = UI_TRK_OFF;
    m.trk_n_freqs = 0;
    m.trk_load_pct = 0;
    m.up_state = UI_UP_NO_CALLSIGN;
    m.gps_state = UI_GPS_OFF;
    m.clock_src = UI_CLK_SERVER;
    fx_start(u, &m);
    fx_taps(u, FX_TAPS_TRACKER);
    (void)hold;
}

G(tracker_decoding)
{
    ui_model_t m = fx_base();
    fx_tracker(&m);
    fx_start(u, &m);
    fx_taps(u, FX_TAPS_TRACKER);
    (void)hold;
}

// Three frequencies in turn, nothing heard yet, upload off, a board without
// a GPS: the clock comes from the time server.
G(tracker_multi)
{
    ui_model_t m = fx_base();
    fx_tracker(&m);
    m.trk_n_freqs = 3;
    m.trk_load_pct = 61;
    m.trk_frames = 0;
    m.trk_sonde = false;
    m.trk_serial[0] = '\0';
    m.trk_type = NULL;
    m.trk_alt_m = INT32_MIN;
    m.trk_age_s = 0;
    m.up_state = UI_UP_OFF;
    m.up_wait = 0;
    m.up_sent = 0;
    m.gps_state = UI_GPS_NONE;
    m.gps_sats = 0;
    m.clock_src = UI_CLK_SERVER;
    fx_start(u, &m);
    fx_taps(u, FX_TAPS_TRACKER);
    (void)hold;
}

G(tracker_overload)
{
    ui_model_t m = fx_base();
    fx_tracker(&m);
    m.trk_n_freqs = 4;
    m.trk_load_pct = 100;
    m.trk_overload = true;
    fx_start(u, &m);
    fx_taps(u, FX_TAPS_TRACKER);
    (void)hold;
}

// A recording played into the decoder: an amateur payload, heard 150 s ago;
// the upload has not started, the GPS has no fix.
G(tracker_recording)
{
    ui_model_t m = fx_base();
    fx_tracker(&m);
    m.trk_state = UI_TRK_REPLAY;
    m.trk_n_freqs = 0;
    m.trk_load_pct = 8;
    m.trk_frames = 87;
    snprintf(m.trk_serial, sizeof(m.trk_serial), "%s", "4FSKTEST-V2");
    m.trk_type = "Horus v2";
    m.trk_alt_m = 31520;
    m.trk_age_s = 150;
    m.up_state = UI_UP_WAITING;
    m.up_wait = 0;
    m.up_sent = 0;
    m.gps_state = UI_GPS_SEARCH;
    m.gps_sats = 0;
    m.clock_src = UI_CLK_SERVER;
    fx_start(u, &m);
    fx_taps(u, FX_TAPS_TRACKER);
    (void)hold;
}

// An SDR client has the radio: the decoder waits. The sonde heard last sent
// no serial and no position; no route to SondeHub, no GPS module answering.
G(tracker_paused)
{
    ui_model_t m = fx_base();
    fx_tracker(&m);
    m.client = true;
    m.client_link = UI_LINK_USB;
    snprintf(m.peer, sizeof(m.peer), "%s", "192.168.7.2");
    m.trk_state = UI_TRK_CLIENT;
    m.trk_load_pct = 0;
    m.trk_frames = 123456;
    m.trk_serial[0] = '\0';
    m.trk_type = "DFM";
    m.trk_alt_m = INT32_MIN;
    m.trk_age_s = 2u * 3600u + 300u;
    m.up_state = UI_UP_NO_UPLINK;
    m.gps_state = UI_GPS_NO_MODULE;
    m.gps_sats = 0;
    m.clock_src = UI_CLK_NONE;
    fx_start(u, &m);
    fx_taps(u, FX_TAPS_TRACKER);
    (void)hold;
}

// Row 1 while held on TRACKER: HOME's label, there is no menu to open.
G(tracker_hold)
{
    g_tracker_decoding(u, hold);
    *hold = fx_hold_at(1200);
}

#undef G

#define FX_G(n) {#n, g_##n, -1}
#define FX_R(n, r) {#n, g_##n, r}

FX_UNUSED static const fx_golden_t FX_GOLDENS[] = {
    FX_G(boot),
    FX_G(home_streaming),
    FX_G(home_ready),
    FX_G(home_nolink),
    FX_G(home_noradio),
    FX_G(home_testsig),
    FX_G(home_lowbat),
    FX_G(wifi_default),
    FX_G(wifi_generated),
    FX_G(wifi_long),
    FX_G(wifi_forced),
    FX_G(wifi_off),
    FX_G(qr_default),
    FX_G(qr_generated),
    FX_G(usb_net),
    FX_G(usb_serial),
    FX_G(usb_serial_once),
    FX_G(usb_failed),
    FX_G(radio_lr2021),
    FX_G(radio_sx),
    FX_G(node),
    FX_G(menu_wifi),
    FX_G(menu_wifi_apoff),
    FX_G(menu_usb),
    FX_G(menu_radio),
    FX_G(menu_node),
    FX_G(edit_channel),
    FX_G(edit_usb),
    FX_G(edit_fe),
    FX_G(edit_screen),
    FX_G(confirm_wifi_off),
    FX_G(newpass),
    FX_G(confirm_serial),
    FX_G(confirm_restart),
    FX_G(restart_prompt),
    FX_G(recovery),
    FX_G(note_cant_wifi_off),
    FX_G(applying),
    FX_G(toast_wifi_off),
    FX_G(restarting),
    FX_G(restarting_serial),
    FX_R(row1_bar, 1),
    FX_R(row1_long, 1),
    FX_R(row1_too_short, 1),
    FX_R(row1_cancel, 1),
    FX_R(row1_vlong, 1),
    FX_R(row1_stuck, 1),
    FX_R(row1_cancelled, 1),
    FX_R(row1_client, 1),
    FX_G(home_wifi_peer),
    FX_G(home_rate_high),
    FX_G(radio_rate_high),
    FX_G(home_freq_range),
    FX_G(home_pmu_charging),
    FX_G(home_lowbat_charging),
    FX_G(node_pmu_charging),
    FX_G(radio_freq_range),
    FX_G(joinqr_too_short),
    FX_G(tracker_off),
    FX_G(tracker_decoding),
    FX_G(tracker_multi),
    FX_G(tracker_overload),
    FX_G(tracker_recording),
    FX_G(tracker_paused),
    FX_R(tracker_hold, 1),
};
#define FX_N_GOLDENS ((int)(sizeof(FX_GOLDENS) / sizeof(FX_GOLDENS[0])))

// Renders golden g into s.
FX_UNUSED static void fx_render(const fx_golden_t *g, ui_t *u, ui_screen_t *s)
{
    ui_hold_t hold = fx_no_hold();
    g->setup(u, &hold);
    ui_view(u, hold, fx_now, s);
}
