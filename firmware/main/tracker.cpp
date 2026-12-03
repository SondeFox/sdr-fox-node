// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Tracker mode (tracker.h): the decoder task, the frequency groups and the
// table of sondes heard. All decoding is libsonde's; this file only moves
// samples into it and keeps what comes out.
//
//   engine task (core 1) --tracker_push_iq--> ring (PSRAM) --> decoder task
//                                                               | sonde_push_iq
//                                                               v
//                                             libsonde context of the group
//                                             the radio is tuned to (one chain
//                                             per frequency) --> sonde table
//
// One libsonde context per group, kept while the radio is elsewhere, so what
// a chain has learned about its sonde (RS41 calibration, DFM serial) survives
// the hops.
#include "tracker.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "engine.h" // plain C header
}
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "sonde.h"

// Internal RAM is what Wi-Fi, lwIP and the radio's capture path live on, and
// there is little of it (about 80 KB free on the W16 once everything runs);
// the board's PSRAM is plentiful but slower. libsonde allocates with
// operator new, and this file and libsonde are the firmware's only C++, so
// its memory is steered here: all but the smallest objects go to PSRAM.
// Measured on the W16 with one RS41 chain: 172 cycles per sample with only
// blocks of 8 KB and more in PSRAM (17 KB of internal RAM per chain: the
// third chain ran out), 185 with this threshold (1 KB per chain, 195 KB of
// PSRAM per chain).
static constexpr size_t kPsramFrom = 512;

static void *alloc(size_t n)
{
    // Small objects: internal RAM, and PSRAM rather than give up when that
    // is momentarily used up (it is short on the boards with a display, and
    // a burst of network traffic can take all of it).
    void *p = n >= kPsramFrom ? heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT)
                              : heap_caps_malloc_prefer(n, 2, MALLOC_CAP_DEFAULT, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        ESP_LOGE("tracker", "out of memory (%u bytes)", (unsigned)n);
        abort(); // no exceptions in this build; operator new must not return null
    }
    return p;
}

void *operator new(size_t n) { return alloc(n ? n : 1); }
void *operator new[](size_t n) { return alloc(n ? n : 1); }
void operator delete(void *p) noexcept { free(p); }
void operator delete[](void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }

#ifdef SONDE_STAGE_PROFILE
// libsonde's stage counters (numeric_profile.h), for bring-up builds.
extern "C" uint32_t sonde_prof_now(void) { return esp_cpu_get_cycle_count(); }
extern "C" uint64_t sonde_prof[8] = {};
#endif

namespace {

const char *TAG = "tracker";

constexpr uint32_t kCfgVersion = 1;
// The iMet and SRS-C50 lanes came to libsonde after the first tracker build:
// the `afsk` setting exists only when the decoder linked in has them.
#ifdef SONDE_DECODERS_AFSK
constexpr bool kHaveAfsk = true;
#else
constexpr bool kHaveAfsk = false;
#endif
// The same for the amateur lanes (Horus Binary, RTTY) and the `horus` and
// `rtty` settings.
#ifdef SONDE_DECODERS_HORUS
constexpr bool kHaveAmateur = true;
#else
constexpr bool kHaveAmateur = false;
#endif
constexpr uint8_t kAmateurAll = TRACKER_AMATEUR_HORUS | TRACKER_AMATEUR_RTTY;
constexpr size_t kPushPairs = 2048;       // 8 ms at 250 kS/s per libsonde push
constexpr size_t kMinPairs = 1024;        // wait for at least this much
constexpr uint32_t kSettleMs = 40;        // dropped after every retune
constexpr uint32_t kDcGuardHz = 4000;     // no chain closer than this to the LO
constexpr uint32_t kStack = 24 * 1024;    // in PSRAM; internal RAM made no difference to speed
constexpr int64_t kSondeTtlUs = 600ll * 1000000;

// ------------------------------------------------------------------ state

struct Group {
    uint32_t centre = 0;                  // what the engine is asked to tune
    uint8_t n = 0;
    uint32_t f[TRACKER_MAX_CHAINS] = {};
    sonde_context ctx = nullptr;
    uint32_t frames = 0;
};

struct Sonde {
    bool used = false;
    char serial[16];
    char subtype[16];
    sonde_type type;
    uint32_t hz;
    uint32_t frame;
    uint32_t frames;
    int64_t seen_us;
    int64_t utc_ms;
    double lat, lon, alt;
    float speed, heading, climb, temp, rh, press, batt;
    int sats;
    bool confirmed, epoch_complete;
};

struct Stats {
    uint32_t frames = 0;        // CRC-valid telemetry frames
    uint32_t pushes = 0;
    uint64_t samples = 0;       // pairs decoded
    uint64_t dropped = 0;       // pairs given up because the decoder fell behind
    uint32_t overruns = 0;      // times that happened
    uint64_t settled = 0;       // pairs discarded after retunes
    uint32_t flushes = 0;
    uint32_t hops = 0;
    uint64_t push_cycles = 0;   // CPU cycles inside sonde_push_iq (wall, incl. preemption)
    uint32_t push_us_max = 0;
    uint32_t ring_peak = 0;
};

SemaphoreHandle_t s_mu;         // config, groups, sondes, stats
tracker_config_t s_cfg;
volatile uint32_t s_cfg_gen = 1;
Group s_groups[TRACKER_MAX_FREQS];
uint8_t s_n_groups;
uint8_t s_cur;                  // group the radio should be on
Sonde s_sondes[TRACKER_MAX_SONDES];
// The sonde heard last, for the display (tracker_status): kept beyond the
// table's ten minutes, until the next one or tracker_clear. s_mu.
struct Last {
    bool have = false;
    char serial[16] = {};
    sonde_type type = SONDE_TYPE_UNKNOWN;
    double alt = NAN;
    int64_t seen_us = 0;
} s_last;
Stats s_st;
TaskHandle_t s_task;
int32_t s_lo_off;
volatile uint32_t s_want_centre;
volatile bool s_preempted;
bool s_no_iq;                   // the front end gives no IQ: nothing here runs
tracker_frame_sink_t volatile s_sink; // every decoded frame goes here too (tracker_set_frame_sink)
void *volatile s_sink_user;
bool s_replaying;               // decoder task: the frames being decoded come from a recording
volatile bool s_clear_req;
// Names for Horus v1/v2 payload numbers (tracker_set_horus_ids). The text is
// kept for the contexts made later; the decoder task hands it to libsonde.
char *s_ids;                    // s_mu
size_t s_ids_len;               // s_mu
volatile uint32_t s_ids_gen;
int s_ids_count;                // s_mu: names libsonde took from it; -1: it refused the list

// SPSC ring of int16 pairs: the engine writes, the decoder reads.
int16_t *s_ring;
uint32_t s_ring_pairs;          // power of two
volatile uint32_t s_head, s_tail;
// Epoch: bumped by the writer at every retune. Everything before `flush_to`
// belongs to the old frequency and is skipped by the reader.
volatile uint32_t s_epoch;
volatile uint32_t s_epoch_lo;
volatile uint32_t s_flush_to;
uint32_t s_w_lo;                // writer: LO of the samples being written
uint32_t s_w_settle;            // writer: pairs still to discard
bool s_w_shedding;              // writer: ring overran, waiting for the reader to drain it
volatile bool s_w_force;        // writer: start a new epoch at the next push
volatile double s_rate = 250000.0;

// Replay of a recording (tracker_replay). The decoder task owns everything
// here while `run` is set; the control side only touches it otherwise.
struct Replay {
    volatile bool run = false;
    volatile bool stop = false;
    uint8_t *data = nullptr;
    size_t len = 0;         // bytes
    int fmt = 0;
    uint32_t rate = 250000;
    uint32_t lo = 0;
    unsigned loops = 1;
    bool realtime = false;
    // progress and result
    bool started = false;
    bool have_result = false;
    bool no_group = false;
    size_t pos = 0;         // pairs into the recording
    unsigned loop = 0;
    uint64_t samples = 0;
    uint32_t frames0 = 0, frames = 0;
    int64_t t0 = 0, wall_us = 0;
    uint32_t cpu0 = 0, cpu_us = 0;
    uint64_t cyc = 0;
    uint32_t push_us_max = 0;
    Group *g = nullptr;
} s_rp;

// CPU accounting: the load over the last second or so (cpu_update, nap).
struct CpuSnap {
    int64_t t_us = 0;
    uint32_t task = 0, idle0 = 0, idle1 = 0;
    uint64_t push_cycles = 0;
    uint64_t samples = 0;
    float task_cpu = 0, core0 = 0, core1 = 0, cyc_per_sample = 0;
} s_cpu;
void nap(TickType_t ticks);

void lock() { xSemaphoreTake(s_mu, portMAX_DELAY); }
void unlock() { xSemaphoreGive(s_mu); }

bool is_amateur(sonde_type t)
{
#ifdef SONDE_DECODERS_HORUS
    return t == SONDE_TYPE_HORUS_V1 || t == SONDE_TYPE_HORUS_V2 || t == SONDE_TYPE_HORUS_V3 ||
           t == SONDE_TYPE_OPENSTRATOKIT;
#else
    (void)t;
    return false;
#endif
}

const char *type_name(sonde_type t)
{
    switch (t) {
    case SONDE_TYPE_RS41: return "RS41";
    case SONDE_TYPE_RS92: return "RS92";
    case SONDE_TYPE_DFM06: return "DFM06";
    case SONDE_TYPE_DFM09: return "DFM09";
    case SONDE_TYPE_DFM17: return "DFM17";
    case SONDE_TYPE_DFM: return "DFM";
    case SONDE_TYPE_M10: return "M10";
    case SONDE_TYPE_M20: return "M20";
    case SONDE_TYPE_IMET4: return "iMet-4";
    case SONDE_TYPE_IMET54: return "iMet-54";
    case SONDE_TYPE_LMS6: return "LMS6";
    case SONDE_TYPE_MEISEI: return "Meisei";
    case SONDE_TYPE_MRZ: return "MRZ";
    case SONDE_TYPE_MTS01: return "MTS01";
#ifdef SONDE_DECODERS_AFSK
    case SONDE_TYPE_IMET: return "iMet";
    case SONDE_TYPE_IMET1: return "iMet-1";
    case SONDE_TYPE_SRSC50: return "SRS-C50";
#endif
#ifdef SONDE_DECODERS_HORUS
    case SONDE_TYPE_HORUS_V1: return "Horus v1";
    case SONDE_TYPE_HORUS_V2: return "Horus v2";
    case SONDE_TYPE_HORUS_V3: return "Horus v3";
    case SONDE_TYPE_OPENSTRATOKIT: return "RTTY";
#endif
    default: return "?";
    }
}

// ---------------------------------------------------------------- config

void defaults(tracker_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->version = kCfgVersion;
    c->enabled = 0;
    c->rs41 = 1;
    c->others = 1;
    c->core = 0;
    c->dwell_ms = 2500;
    c->bw_hz = 25000;
    c->span_hz = 100000;
}

bool valid(const tracker_config_t *c)
{
    if (c->version != kCfgVersion || c->enabled > 1 || c->rs41 > 1 || c->others > 1 || c->core > 1 ||
        c->afsk > (kHaveAfsk ? 1 : 0) || c->amateur > (kHaveAmateur ? kAmateurAll : 0) ||
        c->demod_96k > 1 || c->dc_notch > 1 || c->repeat > TRACKER_MAX_CHAINS ||
        c->n_freqs > TRACKER_MAX_FREQS) {
        return false;
    }
    if (c->dwell_ms < 300 || c->dwell_ms > 60000 || c->bw_hz < 4000 || c->bw_hz > 96000 ||
        c->span_hz > 200000) {
        return false;
    }
    for (unsigned i = 0; i < c->n_freqs; ++i) {
        if (c->freqs[i] < 100000000u || c->freqs[i] > 2500000000u) {
            return false;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (c->freqs[j] == c->freqs[i]) {
                return false;
            }
        }
    }
    return true;
}

void load(void)
{
    defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open("foxnode", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    tracker_config_t tmp;
    size_t len = sizeof(tmp);
    if (nvs_get_blob(h, "trk", &tmp, &len) == ESP_OK && len == sizeof(tmp)) {
        if (!kHaveAfsk) {
            tmp.afsk = 0; // saved by a firmware whose decoder had these lanes
        }
        if (!kHaveAmateur) {
            tmp.amateur = 0;
        }
        if (valid(&tmp)) {
            s_cfg = tmp;
        }
    }
    nvs_close(h);
}

esp_err_t save(const tracker_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("foxnode", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, "trk", c, sizeof(*c));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

// ---------------------------------------------------------------- groups

int cmp_u32(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

// Where to put the group's centre so that no member sits on the LO's DC.
uint32_t pick_centre(const uint32_t *f, unsigned n)
{
    if (n == 1) {
        return f[0]; // the front end's own offset keeps a lone signal off DC
    }
    const uint32_t mid = f[0] + (f[n - 1] - f[0]) / 2;
    for (int k = 0; k <= 16; ++k) {
        for (int sign = -1; sign <= 1; sign += 2) {
            const int64_t c = (int64_t)mid + sign * k * 1000;
            const int64_t lo = c + s_lo_off;
            bool clear = true;
            for (unsigned i = 0; i < n; ++i) {
                if (llabs((int64_t)f[i] - lo) < (int64_t)kDcGuardHz) {
                    clear = false;
                }
            }
            if (clear) {
                return (uint32_t)c;
            }
        }
    }
    return mid;
}

// Called with the lock held, from the decoder task (it owns the contexts).
void rebuild_groups(void)
{
    for (unsigned g = 0; g < TRACKER_MAX_FREQS; ++g) {
        if (s_groups[g].ctx) {
            sonde_context_destroy(s_groups[g].ctx);
        }
        s_groups[g] = Group();
    }
    s_n_groups = 0;
    s_cur = 0;
    if (!s_cfg.enabled || s_cfg.n_freqs == 0 || !(s_cfg.rs41 || s_cfg.others || s_cfg.afsk || s_cfg.amateur)) {
        s_want_centre = 0;
        return;
    }
    uint32_t f[TRACKER_MAX_FREQS];
    unsigned n = s_cfg.n_freqs;
    memcpy(f, s_cfg.freqs, n * sizeof(uint32_t));
    qsort(f, n, sizeof(uint32_t), cmp_u32);
    unsigned i = 0;
    while (i < n && s_n_groups < TRACKER_MAX_FREQS) {
        Group &g = s_groups[s_n_groups++];
        const uint32_t first = f[i];
        while (i < n && g.n < TRACKER_MAX_CHAINS && f[i] - first <= s_cfg.span_hz) {
            g.f[g.n++] = f[i++];
        }
        g.centre = pick_centre(g.f, g.n);
    }
    // Test aid: the first frequency on several chains at once (1 Hz apart, so
    // libsonde sees distinct targets). Measures what N decoding chains cost
    // with a single sonde on the air.
    if (s_cfg.repeat > 1) {
        Group &g = s_groups[0];
        const uint32_t base = g.f[0];
        g.n = 0;
        for (unsigned k = 0; k < s_cfg.repeat && k < TRACKER_MAX_CHAINS; ++k) {
            g.f[g.n++] = base + k;
        }
        g.centre = base;
        s_n_groups = 1;
    }
    s_want_centre = s_groups[0].centre;
}

void on_event(const sonde_event *e, void *user)
{
    if (e->type != SONDE_EVENT_TELEMETRY || !e->telemetry || !e->telemetry->crc_ok) {
        return;
    }
    Group *g = static_cast<Group *>(user);
    const sonde_telemetry *t = e->telemetry;
    const int64_t now = esp_timer_get_time();
    lock();
    ++g->frames;
    ++s_st.frames;
    // The serial goes into JSON as is: keep it to plain characters (those of
    // a sonde's serial, and of an amateur callsign).
    char serial[sizeof(s_sondes[0].serial)];
    snprintf(serial, sizeof(serial), "%s", t->serial);
    for (char *c = serial; *c; ++c) {
        if (!((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || *c == '-' ||
              *c == '/' || *c == '_')) {
            *c = '_';
        }
    }
    // The sonde's slot, else a free one, else the one not heard for longest.
    // A DFM is decoded for a while before its serial has been assembled:
    // such frames carry an empty serial, so their row is found by type and
    // frequency instead, and the same row takes the serial when it arrives.
    const uint32_t hz = (uint32_t)llround(t->frequency_hz);
    Sonde *slot = nullptr, *unnamed = nullptr, *spare = nullptr;
    for (Sonde &s : s_sondes) {
        if (s.used && serial[0] && !strcmp(s.serial, serial)) {
            slot = &s;
            break;
        }
        if (s.used && !s.serial[0] && s.type == t->type && llabs((int64_t)s.hz - (int64_t)hz) < 2000) {
            unnamed = &s;
        }
        if (!spare || (spare->used && (!s.used || s.seen_us < spare->seen_us))) {
            spare = &s;
        }
    }
    if (!slot && unnamed) {
        slot = unnamed;
        memcpy(slot->serial, serial, sizeof(serial)); // still empty, or its name at last
    }
    const bool amateur = is_amateur(t->type);
#ifdef SONDE_DECODERS_HORUS
    if (amateur && t->payload_id >= 0 && t->payload_callsign[0]) {
        // A Horus v1/v2 payload heard before the list named its number has a
        // row under libsonde's placeholder: that row takes the name (or goes,
        // when the name has a row already).
        char was[sizeof(serial)];
        snprintf(was, sizeof(was), "HORUSV%d-%d", t->type == SONDE_TYPE_HORUS_V1 ? 1 : 2, t->payload_id);
        for (Sonde &s : s_sondes) {
            if (s.used && &s != slot && !strcmp(s.serial, was)) {
                if (slot) {
                    s.used = false;
                } else {
                    slot = &s;
                    memcpy(slot->serial, serial, sizeof(serial));
                }
            }
        }
    }
#endif
    const bool fresh = !slot;
    if (!slot) {
        slot = spare;
        memset(slot, 0, sizeof(*slot));
        slot->used = true;
        memcpy(slot->serial, serial, sizeof(serial));
    }
    slot->type = t->type;
    // An amateur payload's subtype only repeats its type ("V2").
    if (t->subtype[0] && !amateur) {
        snprintf(slot->subtype, sizeof(slot->subtype), "%s", t->subtype);
        for (char *c = slot->subtype; *c; ++c) {
            if (*c == '"' || *c == '\\' || (unsigned char)*c < 0x20) {
                *c = '_';
            }
        }
    }
    slot->hz = hz;
    slot->frame = t->frame_counter;
    ++slot->frames;
    slot->seen_us = now;
    slot->utc_ms = t->timestamp_utc_ms;
    slot->lat = t->latitude_deg;
    slot->lon = t->longitude_deg;
    slot->alt = t->altitude_meters;
    slot->speed = (float)t->speed_mps;
    slot->heading = (float)t->heading_deg;
    slot->climb = (float)t->climb_rate_mps;
    // PTU arrives only once the sonde's calibration has been collected: keep
    // the last finite value rather than overwrite it with "not decoded".
    if (isfinite(t->temperature_c)) slot->temp = t->temperature_c;
    else if (fresh) slot->temp = NAN;
    if (isfinite(t->humidity_pct)) slot->rh = t->humidity_pct;
    else if (fresh) slot->rh = NAN;
    if (isfinite(t->pressure_hpa)) slot->press = t->pressure_hpa;
    else if (fresh) slot->press = NAN;
    slot->batt = t->battery_v;
    slot->sats = t->sats;
    slot->confirmed = t->serial_confirmed != 0;
    slot->epoch_complete = t->position_epoch_complete != 0;
    const uint32_t nframes = slot->frames;
    s_last.have = true;
    memcpy(s_last.serial, slot->serial, sizeof(s_last.serial));
    s_last.type = slot->type;
    s_last.alt = slot->alt;
    s_last.seen_us = now;
    unlock();
    if (const tracker_frame_sink_t sink = s_sink) {
        tracker_frame_t f = {};
        f.sonde_utc_ms = t->timestamp_utc_ms;
        f.rx_mono_us = now;
        f.lat_deg = t->latitude_deg;
        f.lon_deg = t->longitude_deg;
        f.alt_m = t->altitude_meters;
        f.speed_mps = t->speed_mps;
        f.heading_deg = t->heading_deg;
        f.climb_mps = t->climb_rate_mps;
        f.temp_c = t->temperature_c;
        f.rh_pct = t->humidity_pct;
        f.press_hpa = t->pressure_hpa;
        f.batt_v = t->battery_v;
        f.freq_hz = hz;
        f.frame_counter = t->frame_counter;
        f.sats = t->sats;
        f.type = (uint8_t)t->type;
        f.flags = (uint8_t)((t->serial_confirmed ? TRACKER_FRAME_SERIAL_CONFIRMED : 0) |
                            (t->position_epoch_complete ? TRACKER_FRAME_EPOCH_COMPLETE : 0) |
                            (s_replaying ? TRACKER_FRAME_REPLAY : 0));
        f.payload_id = -1;
#ifdef SONDE_DECODERS_HORUS
        if (amateur) {
            f.flags |= TRACKER_FRAME_AMATEUR;
            f.payload_id = t->payload_id;
            f.baud_rate = t->baud_rate;
            snprintf(f.payload_callsign, sizeof(f.payload_callsign), "%s", t->payload_callsign);
            // The original whole or not at all: a cut one fails its checksum.
            if (strlen(t->raw_frame_hex) < sizeof(f.raw_hex)) {
                strcpy(f.raw_hex, t->raw_frame_hex);
            }
        }
#endif
        for (int i = 0; i < t->raw_channel_count; ++i) {
            if (!strcmp(t->raw_channels[i].name, "burst_timer")) {
                f.burst_timer = t->raw_channels[i].value;
                f.flags |= TRACKER_FRAME_BURST_TIMER;
            }
        }
        snprintf(f.serial, sizeof(f.serial), "%s", t->serial);
        snprintf(f.subtype, sizeof(f.subtype), "%s", t->subtype);
        sink(&f, s_sink_user);
    }
    if (fresh || nframes % 30 == 0) {
        ESP_LOGI(TAG, "%s %s on %.3f MHz: frame %lu, alt %.0f m, %d sats (%lu frames)", type_name(t->type),
                 t->serial, t->frequency_hz / 1e6, (unsigned long)t->frame_counter, t->altitude_meters, t->sats,
                 (unsigned long)nframes);
    }
}

// The Horus payload names for one context. Decoder task, s_mu held.
void apply_ids(sonde_context ctx)
{
#ifdef SONDE_DECODERS_HORUS
    if (!(s_cfg.amateur & TRACKER_AMATEUR_HORUS)) {
        return; // no Horus lane, nothing to name
    }
    const int n = sonde_set_horus_payload_ids(ctx, s_ids, s_ids_len);
    s_ids_count = n;
    if (n < 0) {
        ESP_LOGW(TAG, "the Horus payload list was refused (%u bytes)", (unsigned)s_ids_len);
    }
#else
    (void)ctx;
#endif
}

sonde_context make_ctx(Group *g)
{
    sonde_config c;
    sonde_config_defaults(&c);
    c.use_worker_thread = 0; // synchronous, on the decoder task
    c.sample_format = SONDE_SAMPLE_INT16_IQ; // libsonde's integer front end
    c.input_sample_rate = 250000.0;
    c.center_frequency_hz = g->f[0];
    c.enable_rs41 = s_cfg.rs41;
    c.enable_all_decoders = s_cfg.others;
    sonde_context ctx = sonde_context_create(&c);
    if (!ctx) {
        return nullptr;
    }
    sonde_set_event_callback(ctx, on_event, g);
    int others = s_cfg.others ? 1 : 0; // SONDE_DECODERS_FSK, by the value it always had
#ifdef SONDE_DECODERS_AFSK
    others |= s_cfg.afsk ? SONDE_DECODERS_AFSK : 0;
#endif
#ifdef SONDE_DECODERS_HORUS
    others |= (s_cfg.amateur & TRACKER_AMATEUR_HORUS ? SONDE_DECODERS_HORUS : 0) |
              (s_cfg.amateur & TRACKER_AMATEUR_RTTY ? SONDE_DECODERS_RTTY : 0);
#endif
    sonde_set_decoders(ctx, s_cfg.rs41, others);
    lock();
    apply_ids(ctx);
    unlock();
    sonde_set_channel_bandwidth(ctx, s_cfg.bw_hz);
    sonde_set_demod_rate(ctx, s_cfg.demod_96k ? 96000.0 : 0.0);
    sonde_set_iq_dc_notch(ctx, s_cfg.dc_notch);
    double f[TRACKER_MAX_CHAINS];
    for (unsigned i = 0; i < g->n; ++i) {
        f[i] = g->f[i];
    }
    sonde_set_scan_targets(ctx, f, g->n);
    return ctx;
}

// ------------------------------------------------------------------ ring

uint32_t ring_avail(void)
{
    return __atomic_load_n(&s_head, __ATOMIC_ACQUIRE) - s_tail;
}

// ------------------------------------------------------------------ task

bool spawn(uint8_t core);
uint32_t task_runtime(TaskHandle_t t);
sonde_context make_ctx(Group *g);

// The recording: megabytes of PSRAM that the uploader, TLS and the next
// recording want back as soon as the replay is over. Called by the decoder
// task while `run` is still set; the pointer is taken out of the struct
// first, because the control side frees what it finds there once `run` is off.
void replay_release(Replay &r)
{
    uint8_t *const data = r.data;
    r.data = nullptr;
    r.len = 0;
    heap_caps_free(data);
}

// One block of the recording through the decoder. Returns false when there
// is nothing to do right now (finished).
void replay_step(int16_t *buf)
{
    Replay &r = s_rp;
    const size_t bpp = r.fmt == TRACKER_REPLAY_CS16 ? 4 : 2; // bytes per pair
    const size_t total = r.len / bpp;
    if (!r.started) {
        r.started = true;
        r.have_result = false;
        r.no_group = false;
        r.pos = 0;
        r.loop = 0;
        r.samples = 0;
        r.cyc = 0;
        r.push_us_max = 0;
        r.g = nullptr;
        // The group to decode with: the first one with a frequency inside
        // the recording's span.
        for (unsigned i = 0; i < s_n_groups && !r.g; ++i) {
            if (llabs((int64_t)s_groups[i].f[0] - (int64_t)r.lo) < (int64_t)r.rate / 2) {
                r.g = &s_groups[i];
            }
        }
        if (r.g && !r.g->ctx) {
            r.g->ctx = make_ctx(r.g);
        }
        if (!r.g || !r.g->ctx || total == 0) {
            r.g = nullptr;
            replay_release(r);
            r.no_group = true;
            r.have_result = true;
            r.run = false;
            return;
        }
#ifdef SONDE_STAGE_PROFILE
        memset(sonde_prof, 0, sizeof(sonde_prof));
#endif
        r.frames0 = s_st.frames;
        r.cpu0 = task_runtime(nullptr);
        r.t0 = esp_timer_get_time();
    }
    size_t n = total - r.pos < kPushPairs ? total - r.pos : kPushPairs;
    if (r.fmt == TRACKER_REPLAY_CS16) {
        memcpy(buf, r.data + 4 * r.pos, n * 4);
    } else {
        // rtl_tcp's (x - 127.4) / 128 on the int16 scale.
        const uint8_t *in = r.data + 2 * r.pos;
        for (size_t i = 0; i < 2 * n; ++i) {
            buf[i] = (int16_t)((int)in[i] * 256 - 32614);
        }
    }
    const uint32_t c0 = esp_cpu_get_cycle_count();
    s_replaying = true; // its frames are marked: a recording is never live telemetry
    sonde_push_iq(r.g->ctx, buf, n, (double)r.rate, (double)r.lo);
    s_replaying = false;
    const uint32_t dc = esp_cpu_get_cycle_count() - c0;
    r.cyc += dc;
    const uint32_t us = dc / (uint32_t)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    if (us > r.push_us_max) {
        r.push_us_max = us;
    }
    r.pos += n;
    r.samples += n;
    if (r.pos >= total) {
        r.pos = 0;
        ++r.loop;
    }
    const bool done = r.loop >= r.loops || r.stop;
    r.frames = s_st.frames - r.frames0;
    r.wall_us = esp_timer_get_time() - r.t0;
    r.cpu_us = task_runtime(nullptr) - r.cpu0;
    if (done) {
        // The context has the recording's sonde in it (calibration, serial
        // under assembly, trusted identity): live frames must not start from
        // that. A fresh one is made when the radio's samples come back.
        lock();
        sonde_context_destroy(r.g->ctx);
        r.g->ctx = nullptr;
        unlock();
        r.g = nullptr;
        replay_release(r);
        r.have_result = true;
        r.run = false;
        ESP_LOGI(TAG, "replay done: %.1f s of signal, %lu frames, %.2f s of CPU (%.1fx real time)",
                 (double)r.samples / r.rate, (unsigned long)r.frames, r.cpu_us / 1e6,
                 r.cpu_us ? (double)r.samples / r.rate / (r.cpu_us / 1e6) : 0.0);
        return;
    }
    int64_t wait = 0;
    if (r.realtime) {
        wait = r.t0 + (int64_t)((double)r.samples / r.rate * 1e6) - esp_timer_get_time();
    }
    if (wait > 1000) {
        nap(pdMS_TO_TICKS(wait / 1000));
    } else if ((r.samples / kPushPairs) % 16 == 0) {
        nap(1); // flat out, or paced and behind: let the tasks below run (idle watchdog)
    }
}

void decode_task(void *arg)
{
    (void)arg;
    uint32_t seen_gen = 0, seen_epoch = 0, seen_ids = s_ids_gen;
    uint32_t lo = 0;
    Group *g = nullptr;
    int64_t group_since = 0;
    s_cpu.t_us = 0; // a new task (start, or a change of core): the load figures start over
    for (;;) {
        if (s_cfg_gen != seen_gen || s_clear_req) {
            lock();
            if (s_cfg_gen != seen_gen) {
                seen_gen = s_cfg_gen;
                const uint8_t core = s_cfg.core;
                rebuild_groups();
                g = nullptr;
                // A replay under way held a group that is gone: it starts
                // over with the new configuration (on whichever task runs it).
                s_rp.started = false;
                if (core != xPortGetCoreID()) {
                    // Hand over to a task on the other core; it owns the
                    // (now empty) groups from here.
                    s_cfg_gen = s_cfg_gen + 1; // the new task builds them again
                    unlock();
                    spawn(core);
                    vTaskDeleteWithCaps(nullptr);
                }
            }
            if (s_clear_req) {
                s_clear_req = false;
                memset(s_sondes, 0, sizeof(s_sondes));
                s_last = Last();
                s_st = Stats();
                s_rp.started = false; // its frame count started from the old counters
                if (!s_rp.run) {
                    s_rp.have_result = false; // and a finished replay's result goes with them
                    s_rp.no_group = false;
                }
                for (Group &gr : s_groups) {
                    gr.frames = 0;
                }
            }
            unlock();
            s_w_force = true;
        }
        if (s_ids_gen != seen_ids) {
            // A new list of Horus payload names: every context there is gets
            // it (those made later take it in make_ctx).
            lock();
            seen_ids = s_ids_gen;
            for (Group &gr : s_groups) {
                if (gr.ctx) {
                    apply_ids(gr.ctx);
                }
            }
            unlock();
        }
        if (s_rp.run) {
            // A recording is converted block by block into a buffer of its
            // own, made at the first replay (the radio's samples need none:
            // they are decoded where they lie in the ring).
            // (From internal RAM while the replay lasts, as the radio's own
            // buffer is: the benchmark figures stay comparable.)
            static int16_t *rbuf;
            if (!rbuf) {
                rbuf = static_cast<int16_t *>(
                    heap_caps_malloc_prefer(kPushPairs * 4, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT));
            }
            if (!rbuf) {
                ESP_LOGE(TAG, "no memory to decode a recording");
                replay_release(s_rp);
                s_rp.no_group = true; // shown as "not decoded"
                s_rp.have_result = true;
                s_rp.run = false;
                continue;
            }
            replay_step(rbuf);
            if (!s_rp.run) {
                heap_caps_free(rbuf);
                rbuf = nullptr;
            }
            s_tail = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE);
            seen_epoch = s_epoch - 1; // pick the radio's frequency up again afterwards
            continue;
        }
        if (s_n_groups == 0 || s_preempted) {
            s_tail = __atomic_load_n(&s_head, __ATOMIC_ACQUIRE); // nothing to decode: stay empty
            nap(pdMS_TO_TICKS(20));
            continue;
        }
        const int64_t now = esp_timer_get_time();
        // A retune happened on the writer's side: skip what the old frequency left.
        const uint32_t epoch = __atomic_load_n(&s_epoch, __ATOMIC_ACQUIRE);
        if (epoch != seen_epoch) {
            seen_epoch = epoch;
            const uint32_t to = s_flush_to;
            if ((int32_t)(to - s_tail) > 0) {
                __atomic_store_n(&s_tail, to, __ATOMIC_RELEASE);
            }
            const uint32_t was = lo;
            lo = s_epoch_lo;
            g = nullptr;
            for (unsigned i = 0; i < s_n_groups; ++i) {
                if ((uint32_t)((int64_t)s_groups[i].centre + s_lo_off) == lo) {
                    g = &s_groups[i];
                }
            }
            if (lo != was || !group_since) {
                group_since = now; // a retune, not an overrun: the dwell starts here
            }
        }
        // Several groups: move on when this one has had its time.
        if (s_n_groups > 1 && group_since && now - group_since >= (int64_t)s_cfg.dwell_ms * 1000) {
            s_cur = (uint8_t)((s_cur + 1) % s_n_groups);
            s_want_centre = s_groups[s_cur].centre;
            group_since = 0; // restarts when the new frequency's samples arrive
            ++s_st.hops;
        }
        const uint32_t avail = ring_avail();
        if (avail > s_st.ring_peak) {
            s_st.ring_peak = avail;
        }
        if (avail < kMinPairs) {
            nap(pdMS_TO_TICKS(4));
            continue;
        }
        // The samples are decoded where they lie: the writer never
        // overwrites what has not been read, and the tail moves on only when
        // the decoder is through with them. Up to the ring's end at most; the
        // rest follows in the next round.
        const uint32_t tail = s_tail;
        const uint32_t at = tail & (s_ring_pairs - 1);
        size_t n = avail < kPushPairs ? avail : kPushPairs;
        if (n > s_ring_pairs - at) {
            n = s_ring_pairs - at;
        }
        if (g && !g->ctx) {
            g->ctx = make_ctx(g);
            if (!g->ctx) {
                ESP_LOGE(TAG, "no memory for a decoder context");
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
        if (!g || !g->ctx) {
            // Samples of a frequency no group claims (config changed under
            // way), or nothing to decode them with: gone.
            __atomic_store_n(&s_tail, tail + (uint32_t)n, __ATOMIC_RELEASE);
            continue;
        }
        // A fixed nominal rate: libsonde rebuilds its filters (and restarts
        // its chains) whenever the rate changes, and the front end's measured
        // rate wanders by a few ppm.
        const double rate = round(s_rate / 1000.0) * 1000.0;
        const uint32_t c0 = esp_cpu_get_cycle_count();
        sonde_push_iq(g->ctx, s_ring + 2 * at, n, rate, (double)lo);
        __atomic_store_n(&s_tail, tail + (uint32_t)n, __ATOMIC_RELEASE);
        const uint32_t dc = esp_cpu_get_cycle_count() - c0;
        const uint32_t us = dc / (uint32_t)CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
        ++s_st.pushes;
        s_st.samples += n;
        s_st.push_cycles += dc;
        if (us > s_st.push_us_max) {
            s_st.push_us_max = us;
        }
        // Keeping up, this loop sleeps whenever the ring runs low. Overloaded
        // (more chains than the core carries) it never would, and the tasks
        // below it on this core (display and button, the idle task and its
        // watchdog) would never run: give them a tick now and then.
        if (s_st.pushes % 16 == 0) {
            nap(1);
        }
    }
}

// The decoder's stack is large and mostly idle depth: PSRAM when the board has it.
bool spawn(uint8_t core)
{
    const bool psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 1024 * 1024;
    return xTaskCreatePinnedToCoreWithCaps(decode_task, "tracker", kStack, nullptr, 3, &s_task, core,
                                           (psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL) | MALLOC_CAP_8BIT) ==
           pdPASS;
}

uint32_t task_runtime(TaskHandle_t t)
{
    TaskStatus_t st; // a null handle is the calling task
    vTaskGetInfo(t, &st, pdFALSE, eRunning);
    return (uint32_t)st.ulRunTimeCounter;
}

void cpu_update(void)
{
    const int64_t now = esp_timer_get_time();
    if (s_cpu.t_us && now - s_cpu.t_us < 500000) {
        return;
    }
    const uint32_t task = s_task ? task_runtime(s_task) : 0;
    const uint32_t i0 = task_runtime(xTaskGetIdleTaskHandleForCore(0));
    const uint32_t i1 = task_runtime(xTaskGetIdleTaskHandleForCore(1));
    const uint64_t pc = s_st.push_cycles, sm = s_st.samples;
    if (s_cpu.t_us) {
        const float wall = (float)(now - s_cpu.t_us);
        s_cpu.task_cpu = (float)(uint32_t)(task - s_cpu.task) / wall;
        s_cpu.core0 = 1.f - (float)(uint32_t)(i0 - s_cpu.idle0) / wall;
        s_cpu.core1 = 1.f - (float)(uint32_t)(i1 - s_cpu.idle1) / wall;
        s_cpu.cyc_per_sample = sm > s_cpu.samples ? (float)(pc - s_cpu.push_cycles) / (float)(sm - s_cpu.samples) : 0;
    }
    s_cpu.t_us = now;
    s_cpu.task = task;
    s_cpu.idle0 = i0;
    s_cpu.idle1 = i1;
    s_cpu.push_cycles = pc;
    s_cpu.samples = sm;
}

// The decoder task's sleep. It also keeps the load figures: taken by the task
// itself once a second they cover the last second whoever reads the status
// and however rarely (the run-time counters are 32 bits of microseconds and
// wrap after 71 minutes), and right after a sleep the task's own counter is
// exact, FreeRTOS having added the last slice when it switched the task out.
void nap(TickType_t ticks)
{
    vTaskDelay(ticks);
    if (esp_timer_get_time() - s_cpu.t_us >= 1000000) {
        lock();
        cpu_update();
        unlock();
    }
}

// Appending printf that never overruns and keeps the string terminated.
struct Out {
    char *p;
    size_t cap, len;
    void add(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (len + 1 >= cap) {
            return;
        }
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(p + len, cap - len, fmt, ap);
        va_end(ap);
        if (n > 0) {
            len += (size_t)n < cap - len ? (size_t)n : cap - len - 1;
        }
    }
    void num(const char *key, double v, int prec)
    {
        if (isfinite(v)) {
            add("\"%s\":%.*f,", key, prec, v);
        } else {
            add("\"%s\":null,", key);
        }
    }
};

} // namespace

// ------------------------------------------------------------- public API

extern "C" bool tracker_built(void) { return true; }
extern "C" bool tracker_has_afsk(void) { return kHaveAfsk; }
extern "C" bool tracker_has_amateur(void) { return kHaveAmateur; }

extern "C" esp_err_t tracker_set_horus_ids(const char *text, size_t len)
{
    if (!s_mu) {
        return ESP_ERR_INVALID_STATE;
    }
    char *copy = nullptr;
    if (text && len) {
        copy = static_cast<char *>(heap_caps_malloc_prefer(len, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT));
        if (!copy) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(copy, text, len);
    } else {
        len = 0;
    }
    lock();
    char *const old = s_ids;
    s_ids = copy;
    s_ids_len = len;
    s_ids_count = 0; // until a decoder has read it
    s_ids_gen = s_ids_gen + 1;
    unlock();
    heap_caps_free(old);
    return ESP_OK;
}

extern "C" esp_err_t tracker_start(void)
{
    s_mu = xSemaphoreCreateMutex();
    load();
    const frontend_t *fe = engine_frontend();
    if (!fe || fe->kind != FE_KIND_IQ) {
        ESP_LOGI(TAG, "this front end gives no IQ: tracker mode needs one (LR2021)");
        s_no_iq = true;
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_lo_off = fe->lo_offset_hz;
    const bool psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 1024 * 1024;
    s_ring_pairs = psram ? 65536u : 16384u; // 262 ms / 66 ms at 250 kS/s
    s_ring = static_cast<int16_t *>(
        heap_caps_malloc(s_ring_pairs * 4, (psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL) | MALLOC_CAP_8BIT));
    if (!s_mu || !s_ring) {
        return ESP_ERR_NO_MEM;
    }
    if (!spawn(s_cfg.core)) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "tracker %s, %u frequenc%s, decoder task on core %u, ring %lu pairs in %s",
             s_cfg.enabled ? "on" : "off", s_cfg.n_freqs, s_cfg.n_freqs == 1 ? "y" : "ies", s_cfg.core,
             (unsigned long)s_ring_pairs, psram ? "PSRAM" : "internal RAM");
    return ESP_OK;
}

extern "C" uint32_t tracker_wanted_centre(void) { return s_ring && !s_rp.run ? s_want_centre : 0; }

// PSRAM a replay's decoders may still have to take (libsonde allocates as it
// goes and cannot fail gracefully): per chain about 200 KB, 30 KB more with
// the Horus lane, 250 KB more with the RTTY lane (its second of history).
extern "C" size_t tracker_replay_reserve(void)
{
    if (!s_mu) {
        return 0;
    }
    lock();
    size_t chains = s_cfg.repeat > 1 ? s_cfg.repeat : s_cfg.n_freqs;
    const uint8_t am = s_cfg.amateur;
    unlock();
    if (chains > TRACKER_MAX_CHAINS) {
        chains = TRACKER_MAX_CHAINS;
    }
    if (chains < 1) {
        chains = 1;
    }
    return chains * (200u + (am & TRACKER_AMATEUR_HORUS ? 30u : 0u) + (am & TRACKER_AMATEUR_RTTY ? 250u : 0u)) * 1024u +
           128u * 1024u;
}

extern "C" void tracker_replay_stop(void)
{
    if (s_rp.run) {
        s_rp.stop = true;
        for (int i = 0; i < 200 && s_rp.run; ++i) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    if (!s_rp.run) {
        // Up to 7 MB of the 8 MB of PSRAM: gone before the next one is allocated.
        heap_caps_free(s_rp.data);
        s_rp.data = nullptr;
        s_rp.len = 0;
    }
}

extern "C" esp_err_t tracker_replay(void *data, size_t len, int fmt, uint32_t rate_hz, uint32_t lo_hz, unsigned loops,
                                    bool realtime)
{
    if (!s_task || (fmt != TRACKER_REPLAY_CU8 && fmt != TRACKER_REPLAY_CS16) || rate_hz < 48000 || !loops) {
        heap_caps_free(data);
        return s_task ? ESP_ERR_INVALID_ARG : ESP_ERR_INVALID_STATE;
    }
    tracker_replay_stop();
    if (s_rp.run) {
        heap_caps_free(data);
        return ESP_ERR_TIMEOUT;
    }
    s_rp.data = static_cast<uint8_t *>(data);
    s_rp.len = len;
    s_rp.fmt = fmt;
    s_rp.rate = rate_hz;
    s_rp.lo = lo_hz;
    s_rp.loops = loops;
    s_rp.realtime = realtime;
    s_rp.started = false;
    s_rp.stop = false;
    s_rp.run = true;
    return ESP_OK;
}

extern "C" void tracker_set_frame_sink(tracker_frame_sink_t sink, void *user)
{
    s_sink = nullptr;
    s_sink_user = user;
    s_sink = sink;
}

extern "C" void tracker_set_preempted(bool preempted)
{
    s_preempted = preempted;
    s_w_force = true;
}

extern "C" void tracker_push_iq(const int16_t *iq, size_t pairs, double rate_hz, uint32_t lo_hz)
{
    if (!s_ring || s_preempted) {
        return;
    }
    s_rate = rate_hz;
    uint32_t head = s_head;
    if (lo_hz != s_w_lo || s_w_force) {
        // New frequency (or the radio is back from a client): the reader
        // drops what it has not read, and the first samples are discarded
        // while the front end's new session settles.
        s_w_force = false;
        s_w_lo = lo_hz;
        s_w_settle = (uint32_t)(rate_hz * kSettleMs / 1000.0);
        s_w_shedding = false; // the reader drops everything unread at a flush
        s_epoch_lo = lo_hz;
        s_flush_to = head;
        __atomic_store_n(&s_epoch, s_epoch + 1, __ATOMIC_RELEASE);
        ++s_st.flushes;
    }
    if (s_w_settle) {
        const uint32_t k = pairs < s_w_settle ? (uint32_t)pairs : s_w_settle;
        s_w_settle -= k;
        s_st.settled += k;
        iq += 2 * k;
        pairs -= k;
        if (!pairs) {
            return;
        }
    }
    const uint32_t used = head - __atomic_load_n(&s_tail, __ATOMIC_ACQUIRE);
    if (s_w_shedding && used > s_ring_pairs / 8) {
        s_st.dropped += pairs;
        return;
    }
    s_w_shedding = false;
    if (pairs > s_ring_pairs - used) {
        // The decoder is not keeping up (more chains than the core can
        // carry). Dropping the tail of every block from here on would leave
        // no frame intact; instead nothing more is taken until the decoder
        // has worked the ring down, so it sees one gap and then unbroken
        // signal until the ring next fills: most frames still decode.
        s_w_shedding = true;
        ++s_st.overruns;
        s_st.dropped += pairs;
        return;
    }
    const uint32_t mask = s_ring_pairs - 1;
    const uint32_t at = head & mask;
    const size_t first = pairs < s_ring_pairs - at ? pairs : s_ring_pairs - at;
    memcpy(s_ring + 2 * at, iq, first * 4);
    memcpy(s_ring, iq + 2 * first, (pairs - first) * 4);
    __atomic_store_n(&s_head, head + (uint32_t)pairs, __ATOMIC_RELEASE);
}

extern "C" void tracker_get_config(tracker_config_t *out)
{
    lock();
    *out = s_cfg;
    unlock();
}

static bool parse_u32(const char *v, uint32_t lo, uint32_t hi, uint32_t *out)
{
    char *end = nullptr;
    const unsigned long x = strtoul(v, &end, 10);
    if (end == v || *end || x < lo || x > hi) {
        return false;
    }
    *out = (uint32_t)x;
    return true;
}

extern "C" esp_err_t tracker_edit(tracker_config_t *c, const char *key, const char *value)
{
    uint32_t x = 0;
    struct {
        const char *key;
        uint8_t *field;
        uint32_t max;
    } const bytes[] = {
        {"enabled", &c->enabled, 1}, {"rs41", &c->rs41, 1},         {"others", &c->others, 1},
        {"afsk", &c->afsk, kHaveAfsk ? 1u : 0u},
        {"core", &c->core, 1},       {"demod_96k", &c->demod_96k, 1}, {"dc_notch", &c->dc_notch, 1},
        {"repeat", &c->repeat, TRACKER_MAX_CHAINS},
    };
    for (const auto &b : bytes) {
        if (!strcmp(key, b.key)) {
            if (!parse_u32(value, 0, b.max, &x)) {
                return ESP_ERR_INVALID_ARG;
            }
            *b.field = (uint8_t)x;
            return ESP_OK;
        }
    }
    if (!strcmp(key, "horus") || !strcmp(key, "rtty")) {
        if (!parse_u32(value, 0, kHaveAmateur ? 1u : 0u, &x)) {
            return ESP_ERR_INVALID_ARG;
        }
        const uint8_t bit = key[0] == 'h' ? TRACKER_AMATEUR_HORUS : TRACKER_AMATEUR_RTTY;
        c->amateur = (uint8_t)(x ? c->amateur | bit : c->amateur & ~bit);
        return ESP_OK;
    }
    if (!strcmp(key, "dwell_ms")) {
        if (!parse_u32(value, 300, 60000, &x)) return ESP_ERR_INVALID_ARG;
        c->dwell_ms = (uint16_t)x;
        return ESP_OK;
    }
    if (!strcmp(key, "bw_hz")) {
        return parse_u32(value, 4000, 96000, &c->bw_hz) ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(key, "span_hz")) {
        return parse_u32(value, 0, 200000, &c->span_hz) ? ESP_OK : ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(key, "freqs")) {
        uint32_t f[TRACKER_MAX_FREQS];
        unsigned n = 0;
        const char *p = value;
        while (*p) {
            char *end = nullptr;
            const double d = strtod(p, &end);
            if (end == p || n >= TRACKER_MAX_FREQS) {
                return ESP_ERR_INVALID_ARG;
            }
            // "404.000" is MHz, "404000000" is Hz.
            const double hz = d < 100000.0 ? d * 1e6 : d;
            if (!(hz >= 100e6 && hz <= 2500e6)) {
                return ESP_ERR_INVALID_ARG;
            }
            f[n++] = (uint32_t)llround(hz);
            p = end;
            while (*p == ',' || *p == ' ' || *p == ';') {
                ++p;
            }
        }
        memcpy(c->freqs, f, n * sizeof(uint32_t));
        memset(c->freqs + n, 0, (TRACKER_MAX_FREQS - n) * sizeof(uint32_t));
        c->n_freqs = (uint8_t)n;
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

extern "C" esp_err_t tracker_commit(const tracker_config_t *c)
{
    if (!valid(c)) {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    const bool changed = memcmp(&s_cfg, c, sizeof(*c)) != 0;
    if (changed) {
        s_cfg = *c;
        s_cfg_gen = s_cfg_gen + 1;
    }
    unlock();
    return changed ? save(c) : ESP_OK;
}

extern "C" void tracker_clear(void) { s_clear_req = true; }

extern "C" void tracker_status(tracker_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = "";
    out->alt_m = NAN;
    if (!s_mu || !s_task) {
        return;
    }
    lock();
    // Read under the lock: a frame is stamped before its handler takes it,
    // so nothing stored is later than this.
    const int64_t now = esp_timer_get_time();
    out->running = true;
    out->state = s_rp.run ? TRACKER_ST_REPLAY
                 : !s_cfg.enabled ? TRACKER_ST_OFF
                 : s_n_groups == 0 ? TRACKER_ST_IDLE
                 : s_preempted ? TRACKER_ST_CLIENT
                               : TRACKER_ST_DECODING;
    out->n_freqs = s_cfg.n_freqs;
    // The writer's flag is up only while the ring drains, a fraction of an
    // overload: held here for ten seconds past the last overrun, as the web
    // page does.
    static uint32_t seen_overruns;
    static int64_t over_us;
    const uint32_t ov = s_st.overruns;
    if (ov < seen_overruns) {
        over_us = 0; // the counters were zeroed
    } else if (ov != seen_overruns || s_w_shedding) {
        over_us = now;
    }
    seen_overruns = ov;
    out->overload = over_us && now - over_us < 10000000 && !s_preempted && s_n_groups && !s_rp.run;
    out->load = s_cpu.task_cpu;
    out->freq_hz = s_n_groups ? s_groups[s_cur < s_n_groups ? s_cur : 0].f[0] : 0;
    out->frames = s_st.frames;
    if (s_last.have) {
        out->have_sonde = true;
        memcpy(out->serial, s_last.serial, sizeof(out->serial));
        out->serial[sizeof(out->serial) - 1] = 0;
        out->type = type_name(s_last.type);
        out->alt_m = s_last.alt;
        out->age_s = (uint32_t)((now - s_last.seen_us) / 1000000);
    }
    unlock();
}

extern "C" size_t tracker_json(char *out, size_t cap)
{
    Out o = {out, cap, 0};
    if (cap) {
        out[0] = 0;
    }
    if (!s_mu || !s_task) {
        // Not started (boot order), no IQ front end, or no memory for the ring or the task.
        o.add("{\"built\":true,\"running\":false,\"no_iq\":%s}", s_no_iq ? "true" : "false");
        return o.len;
    }
    const int64_t now = esp_timer_get_time();
    lock();
    const char *state = !s_cfg.enabled ? "off" : s_n_groups == 0 ? "idle" : s_preempted ? "sdr-client" : "decoding";
    o.add("{\"built\":true,\"running\":true,\"state\":\"%s\",\"enabled\":%d,\"rs41\":%d,\"others\":%d,"
          "\"afsk\":%d,\"has_afsk\":%s,\"horus\":%d,\"rtty\":%d,\"has_amateur\":%s,\"horus_ids\":%d,\"core\":%d,"
          "\"demod_96k\":%d,\"dc_notch\":%d,\"repeat\":%d,\"dwell_ms\":%u,\"bw_hz\":%lu,\"span_hz\":%lu,\"freqs\":[",
          state, s_cfg.enabled, s_cfg.rs41, s_cfg.others, s_cfg.afsk, kHaveAfsk ? "true" : "false",
          s_cfg.amateur & TRACKER_AMATEUR_HORUS ? 1 : 0, s_cfg.amateur & TRACKER_AMATEUR_RTTY ? 1 : 0,
          kHaveAmateur ? "true" : "false", s_ids_count, s_cfg.core,
          s_cfg.demod_96k, s_cfg.dc_notch, s_cfg.repeat,
          s_cfg.dwell_ms, (unsigned long)s_cfg.bw_hz, (unsigned long)s_cfg.span_hz);
    for (unsigned i = 0; i < s_cfg.n_freqs; ++i) {
        o.add("%s%lu", i ? "," : "", (unsigned long)s_cfg.freqs[i]);
    }
    o.add("],\"lo_offset_hz\":%ld,\"groups\":[", (long)s_lo_off);
    for (unsigned i = 0; i < s_n_groups; ++i) {
        const Group &g = s_groups[i];
        o.add("%s{\"centre_hz\":%lu,\"active\":%s,\"frames\":%lu,\"chains\":[", i ? "," : "", (unsigned long)g.centre,
              i == s_cur ? "true" : "false", (unsigned long)g.frames);
        sonde_scan_chain ch[TRACKER_MAX_CHAINS];
        const size_t nc = g.ctx ? sonde_get_scan_chains(g.ctx, ch, TRACKER_MAX_CHAINS) : 0;
        for (unsigned k = 0; k < g.n; ++k) {
            o.add("%s{\"hz\":%lu", k ? "," : "", (unsigned long)g.f[k]);
            if (k < nc) {
                o.add(",\"locked\":%s,\"frames\":%llu,\"since_valid_s\":%.1f", ch[k].ever_locked ? "true" : "false",
                      (unsigned long long)ch[k].frames_decoded,
                      isfinite(ch[k].seconds_since_valid) ? ch[k].seconds_since_valid : 0.0);
            }
            o.add("}");
        }
        o.add("]}");
    }
    const uint32_t stack_free = s_task ? (uint32_t)uxTaskGetStackHighWaterMark(s_task) : 0;
    // The writer's flag is only looked at again by the next push: it means
    // nothing while no input arrives (client, tracker off, replay).
    const bool shedding = s_w_shedding && !s_preempted && s_n_groups && !s_rp.run;
    o.add("],\"stats\":{\"rate_hz\":%.0f,\"shedding\":%s,", (double)s_rate, shedding ? "true" : "false");
    o.add("\"frames\":%lu,\"pushes\":%lu,\"samples\":%llu,\"dropped_samples\":%llu,\"overruns\":%lu,"
          "\"settle_samples\":%llu,\"retunes\":%lu,\"hops\":%lu,\"push_us_max\":%lu,\"cycles_per_sample\":%.1f,"
          "\"task_cpu\":%.3f,\"core0_load\":%.3f,\"core1_load\":%.3f,\"ring_pairs\":%lu,\"ring_fill\":%lu,"
          "\"ring_peak\":%lu,\"stack_free\":%lu,\"heap_internal\":%u,\"heap_internal_min\":%u,\"heap_psram\":%u},"
          "",
          (unsigned long)s_st.frames, (unsigned long)s_st.pushes, (unsigned long long)s_st.samples,
          (unsigned long long)s_st.dropped, (unsigned long)s_st.overruns, (unsigned long long)s_st.settled, (unsigned long)s_st.flushes,
          (unsigned long)s_st.hops, (unsigned long)s_st.push_us_max, s_cpu.cyc_per_sample, s_cpu.task_cpu,
          s_cpu.core0, s_cpu.core1, (unsigned long)s_ring_pairs, (unsigned long)ring_avail(),
          (unsigned long)s_st.ring_peak, (unsigned long)stack_free,
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
#ifdef SONDE_STAGE_PROFILE
    // 0 mixer and CIC, 1 FIR, 2 discriminator, 3 matched-filter lanes, 4 audio lanes, 5 Horus, 6 RTTY.
    o.add("\"stage_cycles\":[%llu,%llu,%llu,%llu,%llu,%llu,%llu],", (unsigned long long)sonde_prof[0],
          (unsigned long long)sonde_prof[1], (unsigned long long)sonde_prof[2], (unsigned long long)sonde_prof[3],
          (unsigned long long)sonde_prof[4], (unsigned long long)sonde_prof[5], (unsigned long long)sonde_prof[6]);
#endif
    {
        const Replay &r = s_rp;
        const double sig_s = (double)r.samples / r.rate;
        o.add("\"replay\":{\"state\":\"%s\",\"loops\":%u,\"loop\":%u,\"signal_s\":%.2f,\"frames\":%lu,"
              "\"wall_s\":%.2f,\"cpu_s\":%.3f,\"x_realtime\":%.2f,\"cycles_per_sample\":%.1f,\"push_us_max\":%lu},",
              r.run ? "running" : r.no_group ? "no-frequency-in-span" : r.have_result ? "done" : "none", r.loops,
              r.loop, sig_s, (unsigned long)r.frames, r.wall_us / 1e6, r.cpu_us / 1e6,
              r.cpu_us ? sig_s / (r.cpu_us / 1e6) : 0.0, r.samples ? (double)r.cyc / (double)r.samples : 0.0,
              (unsigned long)r.push_us_max);
    }
    o.add("\"sondes\":[");
    bool first = true;
    for (Sonde &s : s_sondes) {
        if (!s.used) {
            continue;
        }
        if (now - s.seen_us > kSondeTtlUs) {
            s.used = false;
            continue;
        }
        o.add("%s{\"serial\":\"%s\",\"type\":\"%s\",\"subtype\":\"%s\",\"hz\":%lu,\"frame\":%lu,\"frames\":%lu,"
              "\"age_s\":%.1f,\"confirmed\":%s,\"position_complete\":%s,\"utc_ms\":%lld,",
              first ? "" : ",", s.serial, type_name(s.type), s.subtype, (unsigned long)s.hz, (unsigned long)s.frame,
              (unsigned long)s.frames, (double)(now - s.seen_us) / 1e6, s.confirmed ? "true" : "false",
              s.epoch_complete ? "true" : "false", (long long)s.utc_ms);
        o.num("lat", s.lat, 6);
        o.num("lon", s.lon, 6);
        o.num("alt_m", s.alt, 1);
        o.num("speed_mps", s.speed, 1);
        o.num("heading_deg", s.heading, 1);
        o.num("climb_mps", s.climb, 2);
        o.num("temp_c", s.temp, 2);
        o.num("rh_pct", s.rh, 1);
        o.num("press_hpa", s.press, 2);
        o.num("batt_v", s.batt, 2);
        o.add("\"sats\":%d}", s.sats);
        first = false;
    }
    o.add("]}");
    unlock();
    return o.len;
}
