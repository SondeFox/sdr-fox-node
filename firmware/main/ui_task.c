// SPDX-License-Identifier: MIT OR Apache-2.0
//
// The firmware side of the on-device UI (docs/UI.md §12.4, §9): samples the
// button every 10 ms, rebuilds the status model every 500 ms, renders through
// ui_view()/ui_raster(), flushes dirty pages to the OLED and runs the effects
// the state machine asks for. Pinned to core 0 at priority 2: nothing here
// may delay the sample engine or the LR2021 reader on core 1.
#include "ui_task.h"

#include <stdio.h>
#include <string.h>

#include "board.h"
#include "esp_log.h"
#include "sdkconfig.h"

#if defined(CONFIG_FOXNODE_UI) && CONFIG_FOXNODE_UI && (BOARD_HAS_OLED || BOARD_HAS_BUTTON)
#define UI_ON 1
#else
#define UI_ON 0
#endif

#if UI_ON

#include "battery.h"
#include "driver/gpio.h"
#include "engine.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "frontend.h"
#include "gnss.h"
#include "net.h"
#include "net_usb.h"
#include "oled.h"
#include "rtltcp_server.h"
#include "settings.h"
#include "sondehub.h"
#include "tracker.h"
#include "ui.h"
#include "ui_button.h"
#include "ui_fb.h"
#include "ui_raster.h"
#include "ui_view.h"

static const char *TAG = "ui";

#define CONTRAST_NORMAL 0x7F
#define CONTRAST_DIM 0x08

typedef struct {
    bool home;
    ui_btn_event_t ev;
    uint32_t seq;
} api_msg_t;

// Task-local state.
static ui_t s_ui;
static ui_btn_t s_btn;
static ui_screen_t s_scr;
static ui_qr_cache_t s_qc;
static ui_fb_t s_canon;
static uint8_t s_panel[UI_FB_BYTES];
static ui_model_t s_model;
static bool s_panel_on = true, s_panel_dim, s_panel_synced;
static uint32_t s_handled_seq;

// Shared with the HTTP handlers, under s_mu.
static SemaphoreHandle_t s_mu;
static QueueHandle_t s_evq;
static ui_fb_t s_api_fb;
static ui_screen_t s_api_scr;
static ui_info_t s_api_info;
static ui_hold_t s_api_hold;
static char s_api_state[32];
static bool s_api_qr_ok;
static int s_api_qr_ver, s_api_qr_scale, s_api_qr_x, s_api_qr_y;
static uint32_t s_frame;
static volatile uint32_t s_rendered_seq, s_next_seq;
static volatile bool s_ready, s_running;
static volatile uint32_t s_inject_until;
static volatile bool s_inject;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool button_raw(void)
{
#if BOARD_HAS_BUTTON
    return gpio_get_level(BUTTON_PIN) == 0; // active low
#else
    return false;
#endif
}

static bool inject_active(uint32_t now)
{
    if (!s_inject) {
        return false;
    }
    if ((int32_t)(s_inject_until - now) > 0) {
        return true;
    }
    s_inject = false;
    return false;
}

// ------------------------------------------------------------------ model

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power";
    case ESP_RST_SW: return "sw";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "wdt";
    case ESP_RST_BROWNOUT: return "brown";
    case ESP_RST_DEEPSLEEP: return "deep";
    case ESP_RST_USB: return "usb";
    default: return "other";
    }
}

static void build_model(ui_model_t *m)
{
    node_settings_t cfg, boot;
    settings_get(&cfg);
    settings_boot(&boot);
    net_usb_status_t us;
    net_usb_get_status(&us);
    rtltcp_stats_t rs;
    rtltcp_server_stats(&rs);
    engine_status_t es;
    engine_get_status(&es);

    memset(m, 0, sizeof(*m));
    m->has_usb_otg = us.compiled;
    m->has_battery = BOARD_HAS_BATTERY;
#if BOARD_HAS_LR20XX
    m->fe_choices[0] = FRONTEND_LR2021;
    m->fe_choices[1] = FRONTEND_TESTGEN_IQ;
    m->fe_choices[2] = FRONTEND_TESTGEN_EDGES;
    m->chip = "LR2021";
#else
    m->fe_choices[0] = FRONTEND_SX127X;
    m->fe_choices[1] = FRONTEND_TESTGEN_EDGES;
    m->fe_choices[2] = FRONTEND_TESTGEN_IQ;
    m->chip = es.chip ? es.chip : "SX127x"; // SX1272 or SX1276, once found
#endif
    m->n_fe = 3;
    m->board = BOARD_NAME;
    m->fw = esp_app_get_description()->version;
    m->default_pass = CONFIG_FOXNODE_AP_PASSWORD;

    m->ap_enabled = cfg.ap_enabled;
    m->ap_channel = cfg.ap_channel;
    m->usb_mode = cfg.usb_mode;
    m->frontend = cfg.frontend;
    m->listen_mode = cfg.listen_mode;
    m->screen_off = cfg.screen_off;
    m->boot_usb_mode = boot.usb_mode;
    m->boot_frontend = boot.frontend;
    snprintf(m->ssid, sizeof(m->ssid), "%s", net_ssid());
    snprintf(m->pass, sizeof(m->pass), "%s", cfg.ap_pass);

    m->ap_up = net_ap_up();
    m->ap_forced = net_ap_forced();
    m->stations = net_station_count();

    m->usb_net_running = us.enabled;
    m->usb_host = us.mounted;
    m->usb_suspended = us.suspended;
    m->usb_serial_once = us.serial_once;
    m->usb_failed = us.failed;
    m->usb_kind = (us.mode && strcmp(us.mode, "off")) ? us.mode : "ncm";
    m->usb_rx = us.rx_frames;
    m->usb_tx = us.tx_frames;
    m->usb_tx_drops = us.tx_drops;
    m->usb_tx_retries = us.tx_retries;

    m->client = rs.connected;
    m->client_link = rs.link == RTLTCP_LINK_USB ? UI_LINK_USB : rs.link == RTLTCP_LINK_WIFI ? UI_LINK_WIFI : UI_LINK_NONE;
    snprintf(m->peer, sizeof(m->peer), "%s", rs.peer);
    m->mbit_s = rs.mbit_s;

    const uint8_t fe = boot.frontend; // the front end this boot runs
    m->testgen = fe == FRONTEND_TESTGEN_IQ || fe == FRONTEND_TESTGEN_EDGES;
    m->fe_label = fe == FRONTEND_LR2021 ? "LR2021 raw IQ"
                : fe == FRONTEND_SX127X ? (es.chip && !strcmp(es.chip, "SX1272") ? "SX1272 resynth" : "SX1276 resynth")
                : fe == FRONTEND_TESTGEN_IQ ? "TEST GEN IQ" : "TEST GEN FSK";
    m->fe_ok = es.frontend_ok;
    m->native_iq = es.native_iq;
    m->center_hz = es.center_hz;
    m->listen_hz = es.listen_hz;
    m->rate_hz = es.rate_hz;
    m->max_rate_hz = es.max_rate_hz;
    m->rate_too_high = es.rate_too_high && es.client;
    m->fe_min_hz = es.fe_min_hz;
    m->fe_max_hz = es.fe_max_hz;
    m->freq_out_of_range = es.freq_out_of_range;
    m->in_rate = es.iq_in_rate;
    m->level = es.rssi_dbm; // dBFS on native-IQ front ends
    m->floor = es.floor_dbm;
    m->snr_db = es.snr_db;
    m->afc_hz = es.afc_hz;
    m->duty = es.duty;
    m->profile = es.profile;
    m->mode = es.mode;
    m->edge_overflows = es.edge_overflows;
    m->edges_per_s = es.edges_per_s;
    m->blocks_dropped = es.blocks_dropped;
    m->cpu_load = es.cpu_load;
    if (fe == FRONTEND_LR2021) {
        uint32_t sessions = 0, losses = 0, errors = 0, drops = 0;
        uint16_t peak = 0;
        uint8_t step = 0;
        int last = 0;
        fe_lr2021_stats(&sessions, &losses, &errors, &drops, &peak, &step, &last);
        m->fifo_losses = losses;
        m->fifo_errors = errors;
        m->gain_step = step;
    }

    int mv = -1;
    m->bat_mv = battery_last(&mv) ? mv : -1;
    m->bat_cal = battery_calibrated();
    m->bat_charging = m->bat_mv >= 0 && battery_charging();
    m->uptime_s = es.uptime_s;
    m->heap_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    m->psram_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    m->reset = reset_name(esp_reset_reason());

    // Decoding on the node, its upload, and the GPS or clock (the TRACKER
    // page): three short copies, as everything above.
    tracker_status_t ts;
    tracker_status(&ts);
    m->has_tracker = ts.running;
    static const uint8_t trk[] = {UI_TRK_OFF, UI_TRK_IDLE, UI_TRK_CLIENT, UI_TRK_DECODING, UI_TRK_REPLAY};
    m->trk_state = ts.state < sizeof(trk) ? trk[ts.state] : UI_TRK_OFF;
    m->trk_n_freqs = ts.n_freqs;
    const float load = ts.load * 100.0f;
    m->trk_load_pct = (uint8_t)(load > 0 ? load < 255 ? load + 0.5f : 255 : 0);
    m->trk_overload = ts.overload;
    m->trk_freq_hz = ts.freq_hz;
    m->trk_frames = ts.frames;
    m->trk_sonde = ts.have_sonde;
    memcpy(m->trk_serial, ts.serial, sizeof(m->trk_serial));
    m->trk_serial[sizeof(m->trk_serial) - 1] = 0;
    m->trk_type = ts.type;
    m->trk_alt_m = ts.alt_m > -1e6 && ts.alt_m < 1e6 ? (int32_t)(ts.alt_m + (ts.alt_m < 0 ? -0.5 : 0.5)) : INT32_MIN; // NaN fails both
    m->trk_age_s = ts.age_s;

    sondehub_status_t hs;
    sondehub_status(&hs);
    static const uint8_t up[] = {UI_UP_OFF,       UI_UP_NO_CALLSIGN, UI_UP_NO_CLOCK, UI_UP_NO_UPLINK,
                                 UI_UP_WAITING,   UI_UP_READY,       UI_UP_BLOCKED};
    m->up_state = !hs.running ? UI_UP_NONE : hs.state < sizeof(up) ? up[hs.state] : UI_UP_BLOCKED;
    m->up_wait = (uint16_t)(hs.waiting < 0xffff ? hs.waiting : 0xffff);
    m->up_sent = hs.uploaded;

    m->gps_state = UI_GPS_NONE;
    if (gnss_built()) {
        gnss_status_t gs;
        gnss_status(&gs);
        m->gps_state = !gs.enabled ? UI_GPS_OFF : !gs.seen ? UI_GPS_NO_MODULE : gs.valid ? UI_GPS_FIX : UI_GPS_SEARCH;
        m->gps_sats = (uint8_t)(gs.sats < 0 ? 0 : gs.sats > 255 ? 255 : gs.sats);
    }
    static const uint8_t clk[] = {UI_CLK_NONE, UI_CLK_SERVER, UI_CLK_GPS, UI_CLK_HAND};
    m->clock_src = clk[net_clock_source() & 3];
}

// ---------------------------------------------------------------- effects

static void ed_ap(node_settings_t *s, void *c) { s->ap_enabled = (uint8_t)(intptr_t)c; }
static void ed_channel(node_settings_t *s, void *c) { s->ap_channel = (uint8_t)(intptr_t)c; }
static void ed_screen(node_settings_t *s, void *c) { s->screen_off = (uint8_t)(intptr_t)c; }
static void ed_usb_mode(node_settings_t *s, void *c) { s->usb_mode = (uint8_t)(intptr_t)c; }
static void ed_frontend(node_settings_t *s, void *c) { s->frontend = (uint8_t)(intptr_t)c; }

static void ed_pass(node_settings_t *s, void *c)
{
    snprintf(s->ap_pass, sizeof(s->ap_pass), "%s", (const char *)c);
}

static void ed_recover(node_settings_t *s, void *c)
{
    const bool otg = (bool)(intptr_t)c;
    s->ap_enabled = 1;
    if (otg) {
        s->usb_mode = USB_MODE_NETWORK;
    }
    if (s->ap_channel == 0 || s->ap_channel > 11) {
        s->ap_channel = CONFIG_FOXNODE_AP_CHANNEL;
    }
}

// Puts back only the AP fields, so a web change to anything else that was
// committed meanwhile survives the rollback.
static void ed_restore_ap(node_settings_t *s, void *c)
{
    const node_settings_t *b = c;
    s->ap_enabled = b->ap_enabled;
    s->ap_channel = b->ap_channel;
    memcpy(s->ap_ssid, b->ap_ssid, sizeof(s->ap_ssid));
    memcpy(s->ap_pass, b->ap_pass, sizeof(s->ap_pass));
}

// Live AP change (docs/UI.md §9.1): save, drop a Wi-Fi client if the AP is
// about to stop or restart, apply; on failure put the old AP values back.
static esp_err_t live_ap(settings_edit_fn fn, void *ctx, bool kick)
{
    static node_settings_t before;
    esp_err_t e = settings_update(fn, ctx, &before, NULL);
    if (e != ESP_OK) {
        return e;
    }
    if (kick) {
        rtltcp_server_kick(RTLTCP_LINK_WIFI);
    }
    e = net_ap_apply();
    if (e != ESP_OK) {
        settings_update(ed_restore_ap, &before, NULL, NULL);
        net_ap_apply();
    }
    return e;
}

static void restart_when_released(void)
{
    vTaskDelay(pdMS_TO_TICKS(300)); // the RESTARTING frame is already on the glass
    // Never restart with the button down: BOOT held across a chip reset
    // would land in ROM download mode.
    uint32_t up_since = now_ms();
    for (int i = 0; i < 1000; ++i) {
        if (button_raw()) {
            up_since = now_ms();
        } else if (now_ms() - up_since >= 300) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    net_usb_restart();
}

static esp_err_t run_fx(const ui_fx_t *fx)
{
    const intptr_t a = fx->arg;
    esp_err_t e = ESP_OK;
    switch (fx->kind) {
    case UI_FX_SET_AP:
        ESP_LOGI(TAG, "apply ap_enabled=%d (button)", (int)a);
        e = live_ap(ed_ap, (void *)a, a == 0);
        break;
    case UI_FX_SET_CHANNEL:
        ESP_LOGI(TAG, "apply ap_channel=%d (button)", (int)a);
        e = live_ap(ed_channel, (void *)a, true);
        break;
    case UI_FX_SET_PASS:
        ESP_LOGI(TAG, "apply ap_pass=<new, %u chars> (button)", (unsigned)strlen(fx->pass));
        e = live_ap(ed_pass, (void *)fx->pass, true);
        break;
    case UI_FX_SET_SCREEN:
        ESP_LOGI(TAG, "apply screen_off=%d (button)", (int)a);
        e = settings_update(ed_screen, (void *)a, NULL, NULL);
        break;
    case UI_FX_SET_USB_MODE:
        ESP_LOGI(TAG, "apply usb_mode=%d (button, at restart)", (int)a);
        e = settings_update(ed_usb_mode, (void *)a, NULL, NULL);
        break;
    case UI_FX_SET_FRONTEND:
        ESP_LOGI(TAG, "apply frontend=%d (button, at restart)", (int)a);
        e = settings_update(ed_frontend, (void *)a, NULL, NULL);
        break;
    case UI_FX_RESCAN:
        ESP_LOGI(TAG, "apply rescan (button)");
        engine_rescan();
        break;
    case UI_FX_RECOVER_LINKS: {
        ESP_LOGW(TAG, "apply recovery: links on (button)");
        net_usb_status_t us;
        net_usb_get_status(&us);
        e = settings_update(ed_recover, (void *)(intptr_t)us.compiled, NULL, NULL);
        if (e == ESP_OK) {
            net_usb_cancel_serial_once();
            e = net_ap_apply();
        }
        break;
    }
    case UI_FX_SERIAL_ONCE:
        ESP_LOGW(TAG, "apply serial for flashing, restarting (button)");
        e = net_usb_request_serial_once();
        if (e == ESP_OK) {
            restart_when_released();
        }
        break;
    case UI_FX_RESTART:
        ESP_LOGW(TAG, "apply restart (button)");
        restart_when_released();
        break;
    default:
        break;
    }
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "effect %d failed: %s", (int)fx->kind, esp_err_to_name(e));
    }
    return e;
}

// ----------------------------------------------------------------- render

static void shift_frame(const uint8_t *src, uint8_t *dst, int sh)
{
    for (int p = 0; p < 8; ++p) {
        const uint8_t *s = src + p * UI_FB_W;
        uint8_t *d = dst + p * UI_FB_W;
        for (int x = 0; x < UI_FB_W; ++x) {
            d[x] = x >= sh ? s[x - sh] : 0;
        }
    }
}

static void render(uint32_t now)
{
    const ui_hold_t hold = ui_btn_hold(&s_btn, now);
    ui_view(&s_ui, hold, now, &s_scr);
    ui_raster(&s_scr, &s_qc, &s_canon);

    xSemaphoreTake(s_mu, portMAX_DELAY);
    s_api_fb = s_canon;
    s_api_scr = s_scr;
    ui_get_info(&s_ui, &s_api_info);
    s_api_hold = hold;
    snprintf(s_api_state, sizeof(s_api_state), "%s", ui_state_name(&s_ui));
    s_api_qr_ok = s_scr.qr && s_qc.ok;
    s_api_qr_ver = s_qc.version;
    s_api_qr_scale = s_qc.scale;
    s_api_qr_x = s_qc.x;
    s_api_qr_y = s_qc.y;
    ++s_frame;
    s_rendered_seq = s_handled_seq;
    xSemaphoreGive(s_mu);

    if (oled_state() != OLED_OK) {
        s_panel_synced = false;
        return;
    }
    // Adopt a power or contrast state only once the panel took it: a failed
    // command is sent again on the next render (1 Hz even with the screen off).
    bool synced = true;
    if (!s_panel_synced || s_scr.screen_on != s_panel_on) {
        if (oled_power(s_scr.screen_on) == ESP_OK) {
            s_panel_on = s_scr.screen_on;
            oled_invalidate();
        } else {
            synced = false;
        }
    }
    if (!s_panel_synced || s_scr.dimmed != s_panel_dim) {
        if (oled_contrast(s_scr.dimmed ? CONTRAST_DIM : CONTRAST_NORMAL) == ESP_OK) {
            s_panel_dim = s_scr.dimmed;
        } else {
            synced = false;
        }
    }
    s_panel_synced = synced;
    if (s_scr.screen_on) {
        shift_frame(s_canon.px, s_panel, s_scr.shift);
        oled_flush(s_panel);
    }
}

// ------------------------------------------------------------------- task

static void ui_task(void *arg)
{
    (void)arg;
    oled_init(); // ESP_ERR_NOT_FOUND: headless, oled_service() keeps looking
    battery_init();
    uint32_t now = now_ms();
    ui_init(&s_ui, esp_random, now);
    ui_set_identity(&s_ui, BOARD_NAME, esp_app_get_description()->version); // splash rows
    ui_btn_init(&s_btn, button_raw(), now);
    render(now); // splash
    s_running = true;

    TickType_t last = xTaskGetTickCount();
    uint32_t t_model = now, t_batt = now - 9000, t_render = now;
    bool had_model = false;
    int mv;
    for (;;) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(UI_BTN_SAMPLE_MS));
        now = now_ms();
        bool changed = false;

        const bool raw = button_raw() || inject_active(now);
        const ui_btn_event_t ev = ui_btn_feed(&s_btn, raw, now);
        if (ev != UI_BTN_NONE) {
            ui_event(&s_ui, ev, now);
            changed = true;
        }
        api_msg_t msg;
        while (xQueueReceive(s_evq, &msg, 0) == pdTRUE) {
            if (msg.home) {
                ui_test_home(&s_ui, now);
            } else {
                ui_event(&s_ui, UI_BTN_DOWN, now);
                ui_event(&s_ui, msg.ev, now);
            }
            s_handled_seq = msg.seq;
            changed = true;
        }
        if (s_ready && (!had_model || now - t_model >= 500)) {
            build_model(&s_model);
            ui_set_model(&s_ui, &s_model, now);
            t_model = now;
            had_model = true;
            changed = true;
        }
        if (BOARD_HAS_BATTERY && now - t_batt >= 10000) {
            battery_read(&mv);
            t_batt = now;
        }
        ui_tick(&s_ui, now);
        // Panel recovery can block for a few hundred ms: only while the
        // button is up, so no gesture is timed across it.
        if (!raw && !s_btn.down) {
            oled_service(now);
        }

        const bool on = ui_screen_on(&s_ui);
        if (changed || now - t_render >= (on ? 50u : 1000u)) {
            render(now);
            t_render = now;
        }

        ui_fx_t fx;
        if (ui_take_fx(&s_ui, &fx)) {
            const esp_err_t e = run_fx(&fx);
            now = now_ms();
            ui_fx_done(&s_ui, e == ESP_OK, e == ESP_OK ? NULL : esp_err_to_name(e), now);
            if (button_raw()) {
                ui_btn_disarm(&s_btn); // a press that spanned the effect counts for nothing
            }
            t_model = now - 500; // refresh the model right away
            render(now);
            t_render = now;
            last = xTaskGetTickCount();
        }
    }
}

esp_err_t ui_start(void)
{
    s_mu = xSemaphoreCreateMutex();
    s_evq = xQueueCreate(8, sizeof(api_msg_t));
    if (!s_mu || !s_evq) {
        return ESP_ERR_NO_MEM;
    }
#if BOARD_HAS_BUTTON
    // Input with pull-up, no interrupt (the GPIO ISR service may live on
    // core 1), never an output: BOOT shorts it to GND.
    gpio_config_t io = {
        .pin_bit_mask = 1ull << BUTTON_PIN,
        .mode = GPIO_MODE_INPUT,
#if CONFIG_IDF_TARGET_ESP32 && BUTTON_PIN >= 34
        .pull_up_en = GPIO_PULLUP_DISABLE, // input-only pin: no internal pull; the board has one
#else
        .pull_up_en = GPIO_PULLUP_ENABLE,
#endif
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
#endif
    if (xTaskCreatePinnedToCore(ui_task, "ui", 6144, NULL, 2, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void ui_set_ready(void)
{
    s_ready = true;
}

bool ui_present(void)
{
    return s_running;
}

// -------------------------------------------------------------------- API

static size_t jstr(char *out, size_t cap, const char *s)
{
    size_t n = 0;
    if (cap < 3) {
        return 0;
    }
    if (!s) {
        return (size_t)snprintf(out, cap, "null");
    }
    out[n++] = '"';
    for (; *s && n + 8 < cap; ++s) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c < 0x20 || c == 0x7f) { // bytes >= 0x80 pass through (UTF-8)
            n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    out[n++] = '"';
    out[n] = '\0';
    return n;
}

static const char *panel_name(void)
{
    switch (oled_state()) {
    case OLED_OK: return "ok";
    case OLED_LOST: return "lost";
    default: return "absent";
    }
}

static const char *hold_name(ui_hold_phase_t p)
{
    static const char *n[] = {"none", "bar", "long", "cancel", "vlong", "stuck"};
    return (unsigned)p < 6 ? n[p] : "none";
}

#define APPEND(...)                                                          \
    do {                                                                     \
        int w_ = snprintf(out + n, cap > n ? cap - n : 0, __VA_ARGS__);      \
        if (w_ < 0 || (size_t)w_ >= cap - n) return 0;                       \
        n += (size_t)w_;                                                     \
    } while (0)
#define APPEND_STR(s)                                                        \
    do {                                                                     \
        size_t w_ = jstr(out + n, cap - n, (s));                             \
        if (!w_) return 0;                                                   \
        n += w_;                                                             \
    } while (0)

size_t ui_api_status_json(char *out, size_t cap)
{
    size_t n = 0;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    char st[32];
    snprintf(st, sizeof(st), "%s", s_api_state);
    const bool on = s_api_scr.screen_on;
    xSemaphoreGive(s_mu);
    APPEND("{\"present\":%s,\"panel\":\"%s\",\"screen_on\":%s,\"state\":", s_running ? "true" : "false",
           panel_name(), on ? "true" : "false");
    APPEND_STR(st);
    APPEND("}");
    return n;
}

size_t ui_api_json(char *out, size_t cap)
{
    // Snapshot first, format outside the lock.
    static ui_screen_t scr;
    static ui_info_t info;
    ui_hold_t hold;
    char st[32];
    bool qr_ok;
    int qv, qs, qx, qy;
    uint32_t frame;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    scr = s_api_scr;
    info = s_api_info;
    hold = s_api_hold;
    snprintf(st, sizeof(st), "%s", s_api_state);
    qr_ok = s_api_qr_ok;
    qv = s_api_qr_ver;
    qs = s_api_qr_scale;
    qx = s_api_qr_x;
    qy = s_api_qr_y;
    frame = s_frame;
    xSemaphoreGive(s_mu);

    size_t n = 0;
    APPEND("{\"present\":%s,\"panel\":\"%s\",\"addr\":%u,\"i2c_errors\":%lu,\"i2c_hz\":%lu,", s_running ? "true" : "false",
           panel_name(), oled_addr(), (unsigned long)oled_errors(), (unsigned long)oled_hz());
    APPEND("\"screen_on\":%s,\"dimmed\":%s,\"contrast\":%u,\"shift\":%u,\"state\":", scr.screen_on ? "true" : "false",
           scr.dimmed ? "true" : "false", scr.dimmed ? CONTRAST_DIM : CONTRAST_NORMAL, scr.shift);
    APPEND_STR(st);
    APPEND(",\"page\":");
    APPEND_STR(info.page);
    APPEND(",\"origin\":");
    APPEND_STR(info.origin);
    APPEND(",\"menu\":");
    APPEND_STR(info.menu);
    APPEND(",\"cursor\":%d,\"items\":[", info.cursor);
    for (int i = 0; i < info.n_items && i < 6; ++i) {
        if (i) APPEND(",");
        APPEND_STR(info.items[i]);
    }
    APPEND("],\"edit\":");
    if (info.edit_kind) {
        APPEND("{\"kind\":");
        APPEND_STR(info.edit_kind);
        APPEND(",\"value\":%d}", info.edit_value);
    } else {
        APPEND("null");
    }
    APPEND(",\"hold\":{\"phase\":\"%s\",\"ms\":%lu},\"pending_restart\":[", hold_name(hold.phase),
           (unsigned long)hold.held_ms);
    bool first = true;
    if (info.pending_restart & SETTINGS_PENDING_USB_MODE) {
        APPEND("\"usb_mode\"");
        first = false;
    }
    if (info.pending_restart & SETTINGS_PENDING_FRONTEND) {
        APPEND("%s\"frontend\"", first ? "" : ",");
    }
    APPEND("],\"rows\":[");
    for (int r = 0; r < 8; ++r) {
        if (r) APPEND(",");
        APPEND_STR(scr.row[r]);
    }
    APPEND("],\"inv_rows\":%u,\"inv_cells\":[", scr.inv_rows);
    for (int r = 0; r < 8; ++r) {
        APPEND("%s%lu", r ? "," : "", (unsigned long)scr.inv_cells[r]);
    }
    APPEND("],\"big\":");
    if (scr.big_row >= 0) {
        APPEND("{\"row\":%d,\"text\":", scr.big_row);
        APPEND_STR(scr.big);
        APPEND(",\"grouped\":%s}", scr.big_grouped ? "true" : "false");
    } else {
        APPEND("null");
    }
    APPEND(",\"qr\":");
    if (scr.qr) {
        APPEND("{\"payload\":");
        APPEND_STR(scr.qr_payload);
        APPEND(",\"ok\":%s,\"version\":%d,\"scale\":%d,\"x\":%d,\"y\":%d}", qr_ok ? "true" : "false", qv, qs, qx, qy);
    } else {
        APPEND("null");
    }
    APPEND(",\"frame\":%lu}", (unsigned long)frame);
    return n;
}

size_t ui_api_screen(ui_screen_fmt_t fmt, uint8_t *out, size_t cap, uint32_t *frame, char *state, size_t state_cap)
{
    static ui_fb_t fb;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    fb = s_api_fb;
    if (frame) {
        *frame = s_frame;
    }
    if (state && state_cap) {
        snprintf(state, state_cap, "%s", s_api_state);
    }
    xSemaphoreGive(s_mu);
    switch (fmt) {
    case UI_SCREEN_RAW:
        if (cap < UI_FB_BYTES) {
            return 0;
        }
        memcpy(out, fb.px, UI_FB_BYTES);
        return UI_FB_BYTES;
    case UI_SCREEN_TXT: {
        const size_t need = (size_t)UI_FB_H * (UI_FB_W + 1);
        if (cap < need) {
            return 0;
        }
        size_t n = 0;
        for (int y = 0; y < UI_FB_H; ++y) {
            for (int x = 0; x < UI_FB_W; ++x) {
                out[n++] = ui_fb_get(&fb, x, y) ? '#' : '.';
            }
            out[n++] = '\n';
        }
        return n;
    }
    default:
        return ui_fb_to_pbm(&fb, out, cap, true); // lit = white, like the panel
    }
}

esp_err_t ui_api_press_ms(uint32_t ms)
{
    if (!s_running) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    const uint32_t now = now_ms();
    if (inject_active(now)) {
        return ESP_ERR_INVALID_STATE;
    }
    s_inject_until = now + ms;
    s_inject = true;
    return ESP_OK;
}

esp_err_t ui_api_event(const char *ev)
{
    if (!s_running) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    api_msg_t m = {0};
    if (!strcmp(ev, "home")) {
        m.home = true;
    } else if (!strcmp(ev, "short")) {
        m.ev = UI_BTN_SHORT;
    } else if (!strcmp(ev, "too_short")) {
        m.ev = UI_BTN_TOO_SHORT;
    } else if (!strcmp(ev, "long")) {
        m.ev = UI_BTN_LONG;
    } else if (!strcmp(ev, "cancel")) {
        m.ev = UI_BTN_CANCEL;
    } else if (!strcmp(ev, "vlong")) {
        m.ev = UI_BTN_VLONG;
    } else {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    m.seq = ++s_next_seq;
    xSemaphoreGive(s_mu);
    if (xQueueSend(s_evq, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    for (int i = 0; i < 30; ++i) { // the event is handled and drawn within ~10-20 ms
        if ((int32_t)(s_rendered_seq - m.seq) >= 0) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_ERR_TIMEOUT;
}

#else // no UI on this board

esp_err_t ui_start(void) { return ESP_ERR_NOT_SUPPORTED; }
void ui_set_ready(void) {}
bool ui_present(void) { return false; }
size_t ui_api_screen(ui_screen_fmt_t fmt, uint8_t *out, size_t cap, uint32_t *frame, char *state, size_t state_cap)
{
    (void)fmt; (void)out; (void)cap; (void)frame; (void)state; (void)state_cap;
    return 0;
}
size_t ui_api_json(char *out, size_t cap) { (void)out; (void)cap; return 0; }
size_t ui_api_status_json(char *out, size_t cap) { return (size_t)snprintf(out, cap, "null"); }
esp_err_t ui_api_press_ms(uint32_t ms) { (void)ms; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t ui_api_event(const char *ev) { (void)ev; return ESP_ERR_NOT_SUPPORTED; }

#endif
