// SPDX-License-Identifier: MIT OR Apache-2.0
#include "engine.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "clock.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "fox/afc.h"
#include "fox/iqconv.h"
#include "fox/rtltcp.h"
#include "fox/synth.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "settings.h"
#include "tracker.h"

static const char *TAG = "engine";

#ifndef FOXNODE_DEFAULT_CENTER_HZ
#define FOXNODE_DEFAULT_CENTER_HZ 403000000u
#endif

// ------------------------------------------------------------- profiles

// RxBw values come from offline runs of real RS41/DFM captures through an
// SX127x model (see docs/VALIDATION.md): narrower filters gain sensitivity
// but tolerate less frequency error before the AFC pulls in.
static const fe_profile_t s_profiles[] = {
    {"auto", 12500, 9600, 2400, 20},  // all common sondes decode; least sensitive
    {"rs41", 7800, 4800, 2400, 30},
    {"dfm", 5200, 2500, 2400, 40},
    {"m10-m20", 12500, 9600, 3000, 15},
    {"wide", 20800, 9600, 4000, 15},
};
#define N_PROFILES (sizeof(s_profiles) / sizeof(s_profiles[0]))
// Output rate with no client, and the one SondeFox uses (its minimum).
#define DEFAULT_RATE 250000u

const fe_profile_t *engine_profiles(size_t *count)
{
    *count = N_PROFILES;
    return s_profiles;
}

// ------------------------------------------------------------- messages

typedef enum {
    MSG_RTLTCP,
    MSG_CLIENT,
    MSG_SETTINGS,
    MSG_AFC_RESET,
    MSG_RESCAN,
} msg_type_t;

typedef struct {
    uint8_t type;
    uint8_t id;
    uint32_t param;
} engine_msg_t;

static QueueHandle_t s_msgq;
static QueueHandle_t s_free_q;
static QueueHandle_t s_full_q;
static const frontend_t *s_fe;

static portMUX_TYPE s_status_mux = portMUX_INITIALIZER_UNLOCKED;
static engine_status_t s_status;

static void post(uint8_t type, uint8_t id, uint32_t param)
{
    engine_msg_t m = {.type = type, .id = id, .param = param};
    if (xQueueSend(s_msgq, &m, pdMS_TO_TICKS(20)) != pdTRUE) {
        ESP_LOGW(TAG, "message queue full, dropped msg %u", type);
    }
}

void engine_set_client(bool connected) { post(MSG_CLIENT, 0, connected); }
void engine_rtltcp_command(uint8_t id, uint32_t param) { post(MSG_RTLTCP, id, param); }
void engine_settings_changed(void) { post(MSG_SETTINGS, 0, 0); }
void engine_afc_reset(void) { post(MSG_AFC_RESET, 0, 0); }
void engine_rescan(void) { post(MSG_RESCAN, 0, 0); }
const frontend_t *engine_frontend(void) { return s_fe; }

engine_block_t *engine_take_block(TickType_t wait)
{
    engine_block_t *b = NULL;
    return xQueueReceive(s_full_q, &b, wait) == pdTRUE ? b : NULL;
}

void engine_return_block(engine_block_t *b)
{
    b->len = 0;
    xQueueSend(s_free_q, &b, 0);
}

void engine_get_status(engine_status_t *out)
{
    taskENTER_CRITICAL(&s_status_mux);
    *out = s_status;
    taskEXIT_CRITICAL(&s_status_mux);
}

// ---------------------------------------------------------------- state

#define SWEEP_MAX 64
#define SCAN_STEP_HZ 10000u
#define FLOOR_PROBE_HZ 75000u

typedef enum { SWEEP_NONE, SWEEP_FLOOR, SWEEP_SCAN } sweep_kind_t;
typedef enum { SCAN_OFF, SCAN_SEARCHING, SCAN_LOCKED } scan_state_t;

typedef struct {
    // configuration
    node_settings_t cfg;
    const fe_profile_t *profile;
    // client-facing tuning
    bool client;
    uint32_t rate;
    uint32_t center;
    int32_t client_ppm;
    bool agc;
    int gain;
    // derived
    uint32_t listen;
    uint32_t tuned;       // last frequency sent to the front end
    uint32_t fe_lo, fe_hi; // front end's tunable range
    int32_t carrier_off;
    bool carrier_in_span;
    // tracker mode: the centre the tracker last asked for; 0 while a client
    // has the radio or the tracker has nothing to listen to
    uint32_t trk_centre;
    // DSP
    fox_synth_t synth;
    fox_afc_t afc;
    fox_snr_t snr;
    fox_iqconv_t conv;
    double iq_rate;
    float rssi;
    float snr_db;
    uint8_t amp;
    float last_duty;
    // sweep / scan
    sweep_kind_t sweep;
    uint16_t sw_n, sw_i;
    uint8_t sw_settle;
    uint32_t sw_freq[SWEEP_MAX];
    float sw_rssi[SWEEP_MAX];
    scan_state_t scan;
    uint64_t scan_lost_since;
    uint64_t scan_retry_at;
    // blocks
    engine_block_t *cur;
    engine_block_t *scratch;
    uint32_t blocks_total;
    uint32_t dropped;
    uint32_t stalls;
    // timing
    clock_ext_t clk;
    uint64_t tick_hz;
    uint64_t now;
    uint64_t next_rssi, next_amp, next_afc, next_status;
    uint64_t afc_quiet_since; // 0 = a signal is present (or no AFC step yet)
    uint64_t render_cycles;
    uint64_t load_window_start;
    float load;
    uint64_t edges_at_last_status;
} engine_t;

static engine_t E;

static uint32_t corrected(uint32_t hz)
{
    const double ppm = (double)E.client_ppm + (double)E.cfg.ppm_trim;
    return (uint32_t)llround((double)hz / (1.0 + ppm * 1e-6));
}

static bool fe_in_range(uint32_t hz)
{
    return hz >= E.fe_lo && hz <= E.fe_hi;
}

static void tune_fe(uint32_t rf_hz, bool big)
{
    uint32_t hw = corrected(rf_hz);
    if (hw != E.tuned || big) {
        s_fe->tune(hw, big);
        E.tuned = hw;
    }
}

static void update_carrier(void)
{
    const int64_t off = (int64_t)E.listen + E.afc.correction_hz - (int64_t)E.center;
    const int64_t lim = (int64_t)E.rate / 2 - 10000;
    E.carrier_in_span = off > -lim && off < lim;
    E.carrier_off = (int32_t)(E.carrier_in_span ? off : 0);
    fox_synth_set_offset(&E.synth, E.carrier_off);
}

// The duty-cycle AFC is only meaningful with a signal (fox/afc.h). On noise
// a real SX1276's slicer is not 50/50, and before this gate the correction
// ran to its 8 kHz limit within seconds of boot (T-Beam, 2026-11-07), so an
// idle receiver sat 8 kHz off the requested frequency. Below the SNR gate the
// correction is held through a fade, then relaxed back to zero.
#define AFC_MIN_SNR_DB 6.f
#define AFC_HOLD_S 2u

static void afc_step(float duty)
{
    if (E.snr_db >= AFC_MIN_SNR_DB) {
        E.afc_quiet_since = 0;
        if (fox_afc_update(&E.afc, duty, E.profile->deviation_hz)) {
            tune_fe(E.listen + E.afc.correction_hz, false);
            update_carrier();
        }
        return;
    }
    if (!E.afc_quiet_since) {
        E.afc_quiet_since = E.now;
        return;
    }
    if (E.afc.correction_hz == 0 || E.now - E.afc_quiet_since < E.tick_hz * AFC_HOLD_S) {
        return;
    }
    int32_t c = E.afc.correction_hz - E.afc.correction_hz / 8; // 8 kHz -> 0 in about 5 s
    if (c > -100 && c < 100) {
        c = 0;
    }
    E.afc.correction_hz = c;
    tune_fe(E.listen + E.afc.correction_hz, false);
    update_carrier();
}

static void start_sweep(sweep_kind_t kind)
{
    E.sw_n = 0;
    if (kind == SWEEP_FLOOR) {
        E.sw_freq[E.sw_n++] = E.listen + FLOOR_PROBE_HZ;
        E.sw_freq[E.sw_n++] = E.listen - FLOOR_PROBE_HZ;
    } else {
        uint32_t span = E.rate < 500000u ? E.rate : 500000u;
        int32_t half = (int32_t)span / 2 - 15000;
        if (half < 0) {
            half = 0;
        }
        // 10 kHz raster across the client's span.
        uint32_t lo = ((E.center - (uint32_t)half) + SCAN_STEP_HZ - 1) / SCAN_STEP_HZ * SCAN_STEP_HZ;
        for (uint32_t f = lo; f <= E.center + (uint32_t)half && E.sw_n < SWEEP_MAX; f += SCAN_STEP_HZ) {
            E.sw_freq[E.sw_n++] = f;
        }
        E.scan = SCAN_SEARCHING;
    }
    if (E.sw_n == 0) {
        return;
    }
    E.sweep = kind;
    E.sw_i = 0;
    E.sw_settle = 1;
    tune_fe(E.sw_freq[0], true);
}

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

static void finish_sweep(void)
{
    float sorted[SWEEP_MAX];
    memcpy(sorted, E.sw_rssi, E.sw_n * sizeof(float));
    qsort(sorted, E.sw_n, sizeof(float), cmp_float);
    float floor_dbm = sorted[0];

    if (E.sweep == SWEEP_SCAN) {
        floor_dbm = sorted[E.sw_n / 3]; // lower third: robust to a few occupied channels
        uint16_t best = 0;
        for (uint16_t i = 1; i < E.sw_n; ++i) {
            if (E.sw_rssi[i] > E.sw_rssi[best]) best = i;
        }
        const float margin = E.sw_rssi[best] - floor_dbm;
        if (margin >= 6.f) {
            E.listen = E.sw_freq[best];
            E.scan = SCAN_LOCKED;
            E.scan_lost_since = 0;
            ESP_LOGI(TAG, "scan: locked %lu Hz (%.1f dB over floor %.1f dBm)",
                     (unsigned long)E.listen, margin, floor_dbm);
        } else {
            E.listen = E.center;
            E.scan = SCAN_SEARCHING;
            E.scan_retry_at = E.now + E.tick_hz / 2;
        }
    }
    E.sweep = SWEEP_NONE;
    tune_fe(E.listen + E.afc.correction_hz, true);
    E.snr.floor_dbm = floor_dbm;
    E.snr.rssi_dbm = floor_dbm;
    E.snr.primed = true;
    float d;
    fox_synth_take_duty(&E.synth, 0, &d); // discard the duty window spent hopping
    update_carrier();
}

// Recompute where we listen after a centre/mode/settings change.
static void relisten(void)
{
    E.sweep = SWEEP_NONE;
    switch (E.cfg.listen_mode) {
    case LISTEN_FIXED:
        E.listen = E.cfg.fixed_hz;
        E.scan = SCAN_OFF;
        break;
    case LISTEN_SCAN:
        E.listen = E.center;
        E.scan = SCAN_SEARCHING;
        break;
    default:
        E.listen = (uint32_t)((int64_t)E.center + E.cfg.follow_offset_hz);
        E.scan = SCAN_OFF;
        break;
    }
    if (s_fe->kind == FE_KIND_IQ) {
        // A native-IQ front end captures the whole span around its LO: no
        // sweeps, no AFC (the client sees the real spectrum and does its own
        // channel search), the listen modes do not apply. The LO may sit
        // off the centre; the converter shifts the IQ back (lo_offset_hz).
        E.listen = E.center;
        E.scan = SCAN_OFF;
        tune_fe((uint32_t)((int64_t)E.center + s_fe->lo_offset_hz), true);
        return;
    }
    tune_fe(E.listen + E.afc.correction_hz, true);
    update_carrier();
    if (E.scan == SCAN_SEARCHING) {
        start_sweep(SWEEP_SCAN);
    } else {
        start_sweep(SWEEP_FLOOR);
    }
}

static void apply_settings(bool first)
{
    node_settings_t old = E.cfg;
    settings_get(&E.cfg);
    E.profile = &s_profiles[E.cfg.profile < N_PROFILES ? E.cfg.profile : 0];
    s_fe->set_profile(E.profile);
    fox_synth_set_deviation(&E.synth, E.profile->deviation_hz);
    fox_synth_set_shape(&E.synth, E.profile->shape_us);
    fox_synth_set_invert(&E.synth, E.cfg.invert != 0);
    fox_synth_set_noise(&E.synth, E.cfg.noise);
    if (E.cfg.iq_shift == 255) {
        // Automatic digital gain: noise and weak signals well above the 8-bit
        // floor, strong ones backed off before they clip.
        fox_iqconv_set_auto(&E.conv, 12.f, 25000.f, 1.f / 256.f, 8.f);
    } else {
        fox_iqconv_set_auto(&E.conv, 0.f, 1.f, 1.f, 1.f);
        E.conv.scale = 1.0f / (float)(1u << (E.cfg.iq_shift > 12 ? 12 : E.cfg.iq_shift));
    }
    if (!E.cfg.afc) {
        fox_afc_reset(&E.afc);
    }
    if (!first && s_fe->kind == FE_KIND_IQ && old.lr_gain_step != E.cfg.lr_gain_step && E.agc) {
        s_fe->set_gain(E.agc, E.gain); // front end re-reads the configured step
    }
    if (first || old.listen_mode != E.cfg.listen_mode || old.fixed_hz != E.cfg.fixed_hz ||
        old.follow_offset_hz != E.cfg.follow_offset_hz || old.ppm_trim != E.cfg.ppm_trim ||
        old.afc != E.cfg.afc) {
        relisten();
    }
}

static void flush_full(void)
{
    engine_block_t *b;
    while (xQueueReceive(s_full_q, &b, 0) == pdTRUE) {
        b->len = 0;
        xQueueSend(s_free_q, &b, 0);
    }
    if (E.cur) {
        E.cur->len = 0;
    }
}

static uint64_t render_horizon(void)
{
    return E.now - E.tick_hz / 5000; // 200 us behind real time
}

// Highest client rate worth sending: a native-IQ front end has nothing
// beyond its own rate (the LR2021 gives 250 kS/s), and USB or Wi-Fi carry
// about 0.5 MS/s of cu8. Above it, core 1 cannot keep up (input samples are
// lost) and most blocks are dropped on the link: the client sees noise.
#define LINK_MAX_RATE 600000u

static uint32_t max_rate(void)
{
    if (s_fe->kind == FE_KIND_IQ) {
        const uint32_t native = (uint32_t)(E.iq_rate / 1000.0 + 0.5) * 1000u;
        return native < LINK_MAX_RATE ? native : LINK_MAX_RATE;
    }
    return LINK_MAX_RATE;
}

static bool rate_too_high(uint32_t rate)
{
    return rate > max_rate() + max_rate() / 4;
}

static void set_rate(uint32_t p)
{
    if (p == E.rate) {
        return;
    }
    E.rate = p;
    fox_synth_set_rate(&E.synth, p, render_horizon());
    fox_iqconv_set_rates(&E.conv, E.iq_rate, p);
    flush_full();
    relisten();
    ESP_LOGI(TAG, "rate %lu S/s (%.2f Mbit/s on the wire)", (unsigned long)p, p * 16.0 / 1e6);
    if (rate_too_high(p)) {
        ESP_LOGW(TAG, "the client asked for %lu S/s, but this front end gives %lu S/s and the link carries about "
                      "0.5 MS/s: most of the stream will be lost. Set the client's sample rate to %lu Hz.",
                 (unsigned long)p, (unsigned long)max_rate(), (unsigned long)max_rate());
    }
}

static void handle_rtltcp(uint8_t id, uint32_t p)
{
    switch (id) {
    case FOX_RTLTCP_SET_FREQ:
        if (p != E.center) {
            if (!fe_in_range(p) && fe_in_range(E.center)) {
                ESP_LOGW(TAG, "client tuned %.3f MHz: the %s covers %lu-%lu MHz, so this is noise only",
                         p / 1e6, s_fe->chip ? s_fe->chip() : s_fe->name,
                         (unsigned long)(E.fe_lo / 1000000u), (unsigned long)(E.fe_hi / 1000000u));
            }
            E.center = p;
            relisten();
        }
        break;
    case FOX_RTLTCP_SET_SAMPLE_RATE:
        if (p < 8000u || p > 3200000u) {
            ESP_LOGW(TAG, "ignoring sample rate %lu", (unsigned long)p);
            break;
        }
        set_rate(p);
        break;
    case FOX_RTLTCP_SET_GAIN_MODE:
        E.agc = (p == 0);
        s_fe->set_gain(E.agc, E.gain);
        break;
    case FOX_RTLTCP_SET_GAIN:
        E.gain = (int)p;
        if (!E.agc) {
            s_fe->set_gain(false, E.gain);
        }
        break;
    case FOX_RTLTCP_SET_GAIN_BY_INDEX:
        if (p < s_fe->gain_count) {
            E.agc = false;
            E.gain = s_fe->gain_ladder[p];
            s_fe->set_gain(false, E.gain);
        }
        break;
    case FOX_RTLTCP_SET_FREQ_CORRECTION:
        if ((int32_t)p != E.client_ppm) {
            E.client_ppm = (int32_t)p;
            fox_afc_reset(&E.afc); // the AFC was compensating the old ppm
            relisten();
        }
        break;
    default:
        ESP_LOGI(TAG, "rtl_tcp %s(%ld) not applicable, ignored", fox_rtltcp_cmd_name(id),
                 (long)(int32_t)p);
        break;
    }
}

static void handle_msgs(void)
{
    engine_msg_t m;
    while (xQueueReceive(s_msgq, &m, 0) == pdTRUE) {
        switch (m.type) {
        case MSG_RTLTCP:
            handle_rtltcp(m.id, m.param);
            break;
        case MSG_CLIENT:
            E.client = m.param != 0;
            flush_full();
            fox_synth_restart(&E.synth, render_horizon());
            ESP_LOGI(TAG, "client %s", E.client ? "connected" : "gone");
            // The SDR client always wins the radio; the tracker gets it back
            // (and retunes, see tracker_tick) when the client has gone.
            E.trk_centre = 0;
            tracker_set_preempted(E.client);
            if (!E.client) {
                // Idle at the native rate: a client that asked for 2.4 MS/s
                // must not leave core 1 saturated after it has gone.
                set_rate(DEFAULT_RATE);
            }
            break;
        case MSG_SETTINGS:
            apply_settings(false);
            break;
        case MSG_AFC_RESET:
            fox_afc_reset(&E.afc);
            relisten();
            break;
        case MSG_RESCAN:
            if (E.cfg.listen_mode == LISTEN_SCAN) {
                relisten();
            }
            break;
        }
    }
}

// -------------------------------------------------------------- blocks

static engine_block_t *next_block(void)
{
    engine_block_t *b = NULL;
    if (xQueueReceive(s_free_q, &b, 0) == pdTRUE) {
        return b;
    }
    // Sender is behind: drop the oldest queued block, like rtl_tcp does.
    if (xQueueReceive(s_full_q, &b, 0) == pdTRUE) {
        ++E.dropped;
        b->len = 0;
        return b;
    }
    return NULL;
}

static engine_block_t *out_block(void)
{
    if (!E.client) {
        return E.scratch; // keep the DSP running; discard the output
    }
    if (!E.cur) {
        E.cur = next_block();
    }
    return E.cur ? E.cur : E.scratch;
}

static void block_done(engine_block_t *b)
{
    if (b == E.scratch) {
        b->len = 0;
        return;
    }
    ++E.blocks_total;
    xQueueSend(s_full_q, &b, 0);
    E.cur = NULL;
}

static void render_edges(void)
{
    fox_edge_ring_t *ring = s_fe->edges();
    const uint64_t horizon = render_horizon();
    // Long stall (flash write, debugger): restart rather than burst.
    if (fox_synth_next_time(&E.synth) + E.tick_hz / 10 < horizon) {
        fox_synth_restart(&E.synth, horizon - E.tick_hz / 1000);
        fox_edge_flush(ring); // stale timestamps could alias after a long stall
        ++E.stalls;
    }
    for (;;) {
        engine_block_t *b = out_block();
        const size_t room = (ENGINE_BLOCK_BYTES - b->len) / 2;
        const size_t n = fox_synth_render(&E.synth, ring, horizon, b->data + b->len, room);
        b->len += (uint32_t)(n * 2);
        if (b->len >= ENGINE_BLOCK_BYTES) {
            block_done(b);
        }
        if (n < room) {
            break;
        }
    }
}

// Tracker mode: with no client, listen where the tracker wants to.
static void tracker_tick(void)
{
    if (E.client || s_fe->kind != FE_KIND_IQ) {
        return;
    }
    const uint32_t want = tracker_wanted_centre();
    if (want == E.trk_centre) {
        return;
    }
    E.trk_centre = want;
    if (want) {
        // The tracker takes the radio (first time, after a client, or when
        // it is switched on later): a client's manual gain and its ppm
        // correction were that client's own. Back to the node's settings.
        if (!E.agc) {
            E.agc = true;
            s_fe->set_gain(true, E.gain);
        }
        if (E.client_ppm) {
            E.client_ppm = 0;
            fox_afc_reset(&E.afc);
        }
        E.center = want;
        relisten();
    }
}

static void render_iq(void)
{
    static int16_t in[2 * 256];
    // No client and the tracker is listening: it gets the raw samples, and
    // nothing is converted for the wire.
    const bool to_tracker = !E.client && E.trk_centre != 0;
    for (int guard = 0; guard < 64; ++guard) {
        double rate = E.iq_rate;
        size_t n = s_fe->read_iq(in, 256, &rate);
        if (rate > 0 && fabs(rate - E.iq_rate) > E.iq_rate * 1e-5) {
            E.iq_rate = rate;
            fox_iqconv_set_rates(&E.conv, rate, E.rate);
        }
        if (to_tracker) {
            tracker_push_iq(in, n, E.iq_rate, (uint32_t)((int64_t)E.center + s_fe->lo_offset_hz));
            if (n < 256) {
                break;
            }
            continue;
        }
        size_t off = 0;
        while (off < n) {
            engine_block_t *b = out_block();
            const size_t room = (ENGINE_BLOCK_BYTES - b->len) / 2;
            size_t used = 0;
            size_t w = fox_iqconv_cs16(&E.conv, in + 2 * off, n - off, b->data + b->len, room, &used);
            b->len += (uint32_t)(w * 2);
            off += used;
            if (b->len >= ENGINE_BLOCK_BYTES) {
                block_done(b);
            }
        }
        if (n < 256) {
            break;
        }
    }
}

// ---------------------------------------------------------------- task

static void step_sweep(void)
{
    if (E.sw_settle) {
        --E.sw_settle;
        return;
    }
    float dbm = -127.f;
    s_fe->read_rssi(&dbm);
    E.sw_rssi[E.sw_i++] = dbm;
    if (E.sw_i < E.sw_n) {
        tune_fe(E.sw_freq[E.sw_i], true);
        E.sw_settle = 1;
    } else {
        finish_sweep();
    }
}

static void signal_tasks(void)
{
    if (s_fe->kind == FE_KIND_IQ) {
        // Status only; RSSI shares the bus with the capture, so read it rarely.
        if (E.now >= E.next_rssi) {
            float dbm;
            if (s_fe->read_rssi(&dbm)) {
                E.rssi = dbm;
                E.snr_db = fox_snr_update(&E.snr, dbm, 0.25f);
            }
            E.next_rssi = E.now + E.tick_hz / 4;
        }
        return;
    }
    if (E.sweep != SWEEP_NONE) {
        step_sweep();
        fox_synth_set_amplitude(&E.synth, 0); // noise only while hopping
        return;
    }
    if (E.now >= E.next_rssi) {
        float dbm;
        if (s_fe->read_rssi(&dbm)) {
            E.rssi = dbm;
            E.snr_db = fox_snr_update(&E.snr, dbm, 0.001f);
        }
        E.next_rssi = E.now + E.tick_hz / 1000;
    }
    if (E.now >= E.next_amp) {
        E.amp = E.carrier_in_span ? fox_amplitude_for_snr(E.snr_db, 24, 100) : 0;
        fox_synth_set_amplitude(&E.synth, E.amp);
        E.next_amp = E.now + E.tick_hz / 100;
    }
    if (E.now >= E.next_afc) {
        float duty;
        if (fox_synth_take_duty(&E.synth, E.rate / 20, &duty)) {
            E.last_duty = duty;
            const bool listening = E.cfg.listen_mode != LISTEN_SCAN || E.scan == SCAN_LOCKED;
            if (E.cfg.afc && listening) {
                afc_step(duty);
            }
        }
        E.next_afc = E.now + E.tick_hz / 10;
    }
    // Scan supervision.
    if (E.cfg.listen_mode == LISTEN_SCAN) {
        if (E.scan == SCAN_LOCKED) {
            if (E.snr_db < 3.f) {
                if (!E.scan_lost_since) {
                    E.scan_lost_since = E.now;
                } else if (E.now - E.scan_lost_since > E.tick_hz * 10) {
                    ESP_LOGI(TAG, "scan: signal lost at %lu Hz, rescanning", (unsigned long)E.listen);
                    start_sweep(SWEEP_SCAN);
                }
            } else {
                E.scan_lost_since = 0;
            }
        } else if (E.scan == SCAN_SEARCHING && E.now >= E.scan_retry_at) {
            start_sweep(SWEEP_SCAN);
        }
    }
}

static void publish_status(void)
{
    const uint64_t window = E.now - E.load_window_start;
    if (window > E.tick_hz) {
        E.load = (float)((double)E.render_cycles / (double)window);
        E.render_cycles = 0;
        E.load_window_start = E.now;
    }
    engine_status_t st = {0};
    st.frontend = s_fe->name;
    st.frontend_desc = s_fe->description;
    st.chip = (s_status.frontend_ok && s_fe->chip) ? s_fe->chip() : NULL;
    st.board = BOARD_NAME;
    st.frontend_ok = s_status.frontend_ok;
    st.native_iq = s_fe->kind == FE_KIND_IQ;
    st.client = E.client;
    st.rate_hz = E.rate;
    st.max_rate_hz = max_rate();
    st.rate_too_high = rate_too_high(E.rate);
    st.center_hz = E.center;
    st.listen_hz = E.listen;
    st.lo_offset_hz = s_fe->kind == FE_KIND_IQ ? s_fe->lo_offset_hz : 0;
    if (s_status.frontend_ok && s_fe->range) {
        st.fe_min_hz = E.fe_lo;
        st.fe_max_hz = E.fe_hi;
        st.freq_out_of_range = !fe_in_range(E.tuned);
    }
    // Native IQ: no synthetic carrier; the client sees the real span.
    st.carrier_offset_hz = s_fe->kind == FE_KIND_IQ ? 0 : E.carrier_off;
    st.carrier_in_span = s_fe->kind == FE_KIND_IQ ? true : E.carrier_in_span;
    st.ppm = E.client_ppm + E.cfg.ppm_trim;
    st.agc = E.agc;
    st.gain_tenth_db = E.gain;
    st.profile = E.profile->name;
    st.mode = E.cfg.listen_mode == LISTEN_FIXED ? "fixed" : E.cfg.listen_mode == LISTEN_SCAN ? "scan" : "follow";
    st.scan_state = E.sweep == SWEEP_SCAN ? "sweeping"
                  : E.scan == SCAN_LOCKED ? "locked"
                  : E.scan == SCAN_SEARCHING ? "searching" : "off";
    st.rssi_dbm = E.rssi;
    st.floor_dbm = E.snr.floor_dbm;
    st.snr_db = E.snr_db;
    st.amplitude = E.amp;
    st.afc_hz = E.afc.correction_hz;
    st.duty = E.last_duty;
    const uint64_t edges = E.synth.st.edges;
    st.edges_per_s = (uint32_t)((edges - E.edges_at_last_status) * 10u); // 100 ms window
    E.edges_at_last_status = edges;
    st.edge_overflows = (s_fe->kind == FE_KIND_EDGES) ? s_fe->edges()->overflows : 0;
    st.samples_out = E.synth.st.samples + E.conv.out_count;
    st.blocks_queued = (uint32_t)uxQueueMessagesWaiting(s_full_q);
    st.blocks_total = E.blocks_total;
    st.blocks_dropped = E.dropped;
    st.stalls = E.stalls;
    st.cpu_load = E.load;
    st.iq_clipped = (uint32_t)E.conv.clipped;
    st.iq_scale = E.conv.scale;
    st.iq_in_rate = E.iq_rate;
    st.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    taskENTER_CRITICAL(&s_status_mux);
    s_status = st;
    taskEXIT_CRITICAL(&s_status_mux);
}

static void engine_task(void *arg)
{
    (void)arg;
    E.tick_hz = clock_tick_hz();
    E.now = clock_now64(&E.clk);

    esp_err_t err = s_fe->init(); // on core 1: ISR lands here too
    s_status.frontend_ok = (err == ESP_OK);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "front end %s failed (%s); streaming noise only", s_fe->name,
                 esp_err_to_name(err));
    }

    E.rate = DEFAULT_RATE;
    E.fe_lo = 0;
    E.fe_hi = UINT32_MAX;
    if (s_status.frontend_ok && s_fe->range) {
        s_fe->range(&E.fe_lo, &E.fe_hi);
    }
    // Until a client tunes. An SX1272 has no 400 MHz band: idle at 915 MHz.
    E.center = fe_in_range(FOXNODE_DEFAULT_CENTER_HZ) ? FOXNODE_DEFAULT_CENTER_HZ
             : fe_in_range(915000000u)                ? 915000000u
                                                      : E.fe_lo + (E.fe_hi - E.fe_lo) / 2;

    E.agc = true;
    E.gain = 480;
    E.iq_rate = 250000.0;
    fox_synth_config_t sc = {
        .out_rate_hz = E.rate,
        .tick_hz = E.tick_hz,
        .deviation_hz = 2400,
        .shape_us = 20,
        .amplitude = 24,
        .noise_sigma = 6,
        .seed = 0x5eed,
    };
    fox_synth_init(&E.synth, &sc, render_horizon());
    fox_afc_init(&E.afc, 0.5f, 0.015f, 8000);
    fox_snr_init(&E.snr, 0.2f);
    fox_iqconv_init(&E.conv, E.iq_rate, E.rate, 1.0f / 32.f, 1e-3f);
    if (s_fe->kind == FE_KIND_IQ) {
        // LO at centre + offset: a signal at the centre arrives at -offset.
        fox_iqconv_set_shift(&E.conv, (float)s_fe->lo_offset_hz);
    }
    if (s_status.frontend_ok) {
        s_fe->set_gain(true, E.gain);
        apply_settings(true);
    } else {
        settings_get(&E.cfg);
        E.profile = &s_profiles[0];
    }
    E.load_window_start = E.now;

    static fox_edge_ring_t empty_ring;
    static uint32_t empty_buf[2];
    fox_edge_ring_init(&empty_ring, empty_buf, 2);

    for (;;) {
        E.now = clock_now64(&E.clk);
        handle_msgs();
        if (s_status.frontend_ok) {
            tracker_tick();
            if (s_fe->poll) {
                s_fe->poll(E.now);
            }
            signal_tasks();
        }
        const uint32_t c0 = clock_now32();
        if (s_fe->kind == FE_KIND_IQ && s_status.frontend_ok) {
            render_iq();
        } else if (s_status.frontend_ok) {
            render_edges();
        } else {
            // No radio: keep a well-formed noise stream flowing.
            fox_synth_set_amplitude(&E.synth, 0);
            engine_block_t *b = out_block();
            const size_t room = (ENGINE_BLOCK_BYTES - b->len) / 2;
            size_t n = fox_synth_render(&E.synth, &empty_ring, render_horizon(), b->data + b->len, room);
            b->len += (uint32_t)(n * 2);
            if (b->len >= ENGINE_BLOCK_BYTES) block_done(b);
        }
        E.render_cycles += (uint32_t)(clock_now32() - c0);
        if (E.now >= E.next_status) {
            publish_status();
            E.next_status = E.now + E.tick_hz / 10;
        }
        // Always block for a tick so core 1's idle task (and its watchdog)
        // gets time; rendering is horizon-based, so the next pass catches up.
        vTaskDelay(1);
    }
}

esp_err_t engine_start(void)
{
    node_settings_t cfg;
    settings_get(&cfg);
    switch (cfg.frontend) {
    case FRONTEND_TESTGEN_EDGES: s_fe = &fe_testgen_edges; break;
    case FRONTEND_TESTGEN_IQ: s_fe = &fe_testgen_iq; break;
    case FRONTEND_LR2021: s_fe = &fe_lr2021; break;
    default: s_fe = &fe_sx127x; break;
    }
    s_status.frontend = s_fe->name;

    s_msgq = xQueueCreate(32, sizeof(engine_msg_t));
    // Block pool: in PSRAM when the board has it (W12: 8 MB), so internal RAM
    // stays free for Wi-Fi/lwIP (a 32 KB TCP send buffer plus driver buffers
    // while streaming) and the front end's capture ring. Without PSRAM
    // (classic ESP32 boards: T3, T-Beam, Heltec V2), 8 blocks (131 ms at
    // 250 kS/s): every frame in flight is held twice there (an lwIP pbuf and
    // a Wi-Fi TX buffer), and a 10-block pool left so little that the heap ran
    // out a few seconds into a stream and the node stopped answering.
    const bool psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 1024 * 1024;
    const size_t want_blocks = psram ? 32 : 8;
    const size_t reserve = 64 * 1024 + (s_fe->kind == FE_KIND_IQ ? 64 * 1024 : 0);
    s_free_q = xQueueCreate(want_blocks, sizeof(engine_block_t *));
    s_full_q = xQueueCreate(want_blocks, sizeof(engine_block_t *));
    size_t n = 0;
    while (n < want_blocks) {
        engine_block_t *b = NULL;
        if (psram) {
            b = heap_caps_malloc(sizeof(engine_block_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        } else if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) > reserve + sizeof(engine_block_t)) {
            b = heap_caps_malloc(sizeof(engine_block_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (!b) break;
        b->len = 0;
        xQueueSend(s_free_q, &b, 0);
        ++n;
    }
    // Where output nobody takes is written: never read, so PSRAM where the pool is there too.
    E.scratch = heap_caps_malloc_prefer(sizeof(engine_block_t), 2,
                                        (psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL) | MALLOC_CAP_8BIT,
                                        MALLOC_CAP_8BIT);
    if (n < 3 || !E.scratch) {
        ESP_LOGE(TAG, "not enough memory for the block pool (%u blocks)", (unsigned)n);
        return ESP_ERR_NO_MEM;
    }
    E.scratch->len = 0;
    ESP_LOGI(TAG, "front end %s, %u x %u-byte blocks in %s (%.0f ms at 250 kS/s), free internal %u",
             s_fe->name, (unsigned)n, ENGINE_BLOCK_BYTES, psram ? "PSRAM" : "internal RAM",
             n * ENGINE_BLOCK_BYTES / 500.0, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    BaseType_t ok = xTaskCreatePinnedToCore(engine_task, "engine", 6144, NULL,
                                            configMAX_PRIORITIES - 3, NULL, 1);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
